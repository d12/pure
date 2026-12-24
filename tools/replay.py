#!/usr/bin/env python3
"""Replays traces recorded from a Rails app (tools/railsrecord.rb) through a Pure port and says where they differ.

  python3 tools/replay.py --sql crux-app-pure/schema.sh --app crux-app-pure/replay.pure TRACE.json|DIR... [--json] [--keep DIR]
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
import html, argparse, base64, functools, glob, hashlib, json, queue, os, re, secrets, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PURE = os.path.join(ROOT, "build", "pure")



def doubles_resolved(calls):
    """A recorded double ({"double", "ref"}) becomes the object its stubbed methods answered ({method: result}, from the
    calls made on it, "to": "double:REF"), so a port reading a Stripe-shaped JSON object sees what the Ruby code saw."""
    answers = {}
    for c in calls:
        to = c.get("to", "")
        if to.startswith("double:") and "result" in c:
            answers.setdefault(to[7:], {}).setdefault(c.get("method", ""), c["result"])

    def res(v, seen):
        if isinstance(v, dict):
            if "double" in v and "ref" in v and str(v["ref"]) not in seen:
                return {k: res(x, seen | {str(v["ref"])}) for k, x in answers.get(str(v["ref"]), {}).items()}
            return {k: res(x, seen) for k, x in v.items()}
        if isinstance(v, list):
            return [res(x, seen) for x in v]
        return v
    return [dict(c, **({"result": res(c["result"], frozenset())} if "result" in c else {})) for c in calls]

def columns(sql):
    """table -> column names, from the \\copy lines tools/railsschema.py writes"""
    out = {}
    for m in re.finditer(r'^\\copy \(SELECT (.*?) FROM "([^"]+)" ORDER BY', open(sql).read(), re.M):
        out[m.group(2)] = re.findall(r'"([^"]+)"', m.group(1))
    return out


def project(text, have, want):
    """COPY rows recorded with columns `have`, cut to `want` (a subset, by name)"""
    if not text or not have or have == want:
        return text
    ix = [have.index(c) for c in want]
    return "".join("\t".join(f[i] for i in ix) + "\n" for f in (l.split("\t") for l in text.split("\n") if l))


def files_of(app):
    first = open(app).readline()
    libs = first[len("; load:"):].split() if first.startswith("; load:") else []
    # as the compiler finds them: the working directory, the app's directory and its parents, then Pure's root (lib/,
    # framework/), so an app in another repository (Pure as its submodule) names its own files and Pure's alike
    def find(f):
        if os.path.exists(f):
            return os.path.abspath(f)
        d = os.path.dirname(os.path.abspath(app))
        while True:
            if os.path.exists(os.path.join(d, f)):
                return os.path.join(d, f)
            if os.path.dirname(d) == d:
                return os.path.join(ROOT, f)
            d = os.path.dirname(d)
    return [find(f) for f in libs] + [app]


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
        x, y = json.dumps(a), json.dumps(b)  # long texts from just before where they part
        i = next((i for i, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y)))
        i = max(0, i - 30) if i > 60 else 0
        out.append(f"{path}: Rails {'...' * (i > 0)}{x[i:i + 80]}, Pure {'...' * (i > 0)}{y[i:i + 80]}")


def packed(x):
    """the value of a jsonb cell that is a string of JSON (a stored request body): its keys' order isn't part of it"""
    if not x.startswith('"'):
        return None
    try:
        return json.loads(json.loads(x.replace("\\\\", "\\")))
    except ValueError:
        return None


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
                    if x != y and f"{t}.{c}" not in ignore and (packed(x) is None or packed(x) != packed(y)):
                        at = next((j for j in range(min(len(x), len(y))) if x[j] != y[j]), min(len(x), len(y)))
                        lo = max(0, at - 20)  # long cells: from just before the first difference
                        pre = "…" if lo else ""
                        out.append(f"{t} {k}.{c}: {label[0]} {pre + x[lo:lo + 60]!r}, {label[1]} {pre + y[lo:lo + 60]!r}")
    return out


# the default (--per-trace is the old way): every trace through one long-lived `pure query` console per worker.  A process start (loading and
# compiling the port) is ~90 ms and four of them were nearly all of a trace's cost; a form is ~2 ms.  The rows load into
# a database value (db-empty, the port's load.T row functions, as `pure load` calls them) instead of a directory.
def helpers(cols):
    """the generated file: a state record and, per table, a loader over COPY text (one row per line)"""
    out = ["; generated by tools/replay.py --one-process: rows into a database value, then the request and the dump",
           "(rec rp.st (d db) (bad bytes))"]
    for t in sorted(cols):
        out.append(f'(def rl.{t} ((s rp.st) (text bytes)) rp.st (let ls (text.split text "\\n") (for i 0 (len ls) a s (let l (get ls i "") '
                   f'(if (or (== (len l) 0) (bytes.eq l "\\\\.")) a (case pg.row (load.{t} (. rp.st d a) l) (put (d2) (new rp.st d2 (. rp.st bad a))) (skip () a) '
                   f'(bad (w) (new rp.st (. rp.st d a) (bytes.cat3 (. rp.st bad a) (bytes.cat3 "{t}: " w "\\n") "")))))))))')
    out.append('(def rp.trace ((pre rp.st) (post rp.st) (r replay.req)) bytes (let bad (bytes.concat (. rp.st bad pre) (. rp.st bad post)) '
               '(if (> (len bad) 0) (bytes.concat "E" bad) (bytes.cat3 "O" (replay.run (. rp.st d pre) r) (bytes.concat "\\n\\x01\\n" (dump.all (. rp.st d post)))))))')
    return "\n".join(out) + "\n"


class Worker:
    """one `pure query` console; ask() sends a form and a sentinel (1) and reads up to the sentinel's answer"""
    def __init__(self, files, keys, d, table):
        self.d = d
        db = os.path.join(d, "db")  # `pure query` reads a directory; every trace builds its own database value instead
        e = load(files, db, {table: ""}, keys, d, "empty")
        if e:
            sys.exit("replay: " + e[-2000:])
        self.err = open(os.path.join(d, "stderr"), "w+")
        self.p = subprocess.Popen([PURE, "query", *files, "--db", db, *keys], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=self.err, text=True, env=xenv(d), bufsize=1)

    def ask(self, form):
        open(os.path.join(self.d, "exec"), "w").close()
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
        err = self.err.read()
        return (vals[-1] if vals else None), err, open(os.path.join(self.d, "exec")).read()


def trace_text(trace, a):
    """the trace as replayed: --alias applied (the cache keys this text)"""
    text = open(trace, encoding="utf-8").read()
    for al in a.alias:
        old, _, new = al.partition("=")
        text = text.replace(old, new)
    return text


UUID = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}")


def root_of(body, names):
    """A React page's root as a JSON object, { attribute: value }, or None: the document around it (script tags, bundles) isn't compared."""
    tag = re.search(r"<[a-z]+\s[^>]*\b" + re.escape(names[-1]) + r'="[^>]*>', body)
    if not tag:
        return None
    at = {n: html.unescape(v) for n, v in re.findall(r'([\w-]+)="([^"]*)"', tag.group(0)) if n in names}
    for n, v in at.items():
        try:
            at[n] = json.loads(v)
        except ValueError:
            pass
    return json.dumps(at)


def loose(page):
    """An HTML page without what a browser ignores: the doctype's case, white space that breaks lines or indents beside a tag, the order of a tag's attributes, a void tag's slash."""
    if not re.match(r"\s*<(!doctype|html)\b", page, re.I):
        return page
    page = re.sub(r"\A(\s*)<!doctype", r"\1<!doctype", page, flags=re.I)  # the doctype's case
    page = re.sub(r"(?<=>)\s+|\s+(?=<)", lambda m: " " if m.group(0) == " " else "", page)
    return re.sub(r'<([a-zA-Z][\w-]*)((?:\s+[^\s=>/"]+(?:="[^"]*")?)*)\s*/?>',
                  lambda m: "<" + " ".join([m.group(1)] + sorted(re.findall(r'[^\s=>/"]+(?:="[^"]*")?', m.group(2)))) + ">", page)


def fresh(body, tables, known, rx=UUID):
    """body and rows with each UUID (or rx match) not in known named by its first appearance (body first, then tables by name)"""
    names = {}
    def sub(m):
        u = m.group(0)
        return u if u in known else names.setdefault(u, f"uuid-{len(names) + 1}")
    body = rx.sub(sub, body)
    return body, {t: [rx.sub(sub, l) for l in tables[t]] for t in sorted(tables)}


def request_of(tr, a):
    """the trace's request as a Pure (new replay.req ...) form"""
    q = tr["request"]
    # the old app's own session cookie is left out (the adapter signs the user in its own way); other cookies (a
    # language preference) are passed on
    cookies = "; ".join(c.strip() for c in q["headers"].get("cookie", "").split(";") if c.strip() and not c.strip().startswith(a.session_cookie + "="))
    hdr = "".join(f"{k}: {v}\r\n" for k, v in q["headers"].items() if v and k != "cookie") + (f"cookie: {cookies}\r\n" if cookies else "")
    # --spec-header: a header naming a stub the recording's example had (the adapter reads it), for traces whose spec matches
    hdr += "".join(f"{x.partition('=')[2]}\r\n" for x in a.spec_header if re.search(x.partition("=")[0], tr.get("spec") or ""))
    # the outside calls the recording's spec stubbed (tools/railsrecord.rb "calls"), as JSON in base64 for the adapter to
    # answer the port's own contract calls from
    if tr.get("files"):  # files the app had stored (railsrecord.rb RECORD_FILES), as [path, base64, ...], for the adapter to put where the port keeps them
        hdr += "x-replay-files: " + base64.b64encode(json.dumps([x for kv in tr["files"].items() for x in kv], separators=(",", ":")).encode()).decode() + "\r\n"
    if tr.get("calls"):
        hdr += "x-replay-calls: " + base64.b64encode(json.dumps(doubles_resolved(tr["calls"]), separators=(",", ":")).encode()).decode() + "\r\n"
    body = base64.b64decode(q["body_base64"]) if q.get("body_base64") else q["body"]
    return (f"(new replay.req {pstr(q['method'])} {pstr(q['path'])} {pstr(q['query'])} {pstr(hdr)} "
            f"{pstr(body)} {int(tr['now_ms'])} {int(tr['viewer'] or -1)})")


def run(trace, a, cols, files, keys, worker=None):
    text = trace_text(trace, a)
    res0 = {"thash": h(text.encode())}
    tr = json.loads(text)
    # a trace may hold every table of the old app (RECORD_SQL of the whole schema); the port loads the ones it has, and a
    # write to one it lacks is reported, since it is behaviour the port cannot show yet
    missing = sorted(t for t in tr["pre"] if t not in cols and tr["pre"][t] != tr["post"].get(t, ""))
    tr["pre"] = {t: v for t, v in tr["pre"].items() if t in cols}
    tr["post"] = {t: v for t, v in tr["post"].items() if t in cols}
    for side in ("pre", "post"):  # recorded with more columns than the port keeps (--drop): keep the port's, by name
        tr[side] = {t: project(v, a.trace_cols.get(t), cols[t]) for t, v in tr[side].items()}
    tmp = None if worker else tempfile.mkdtemp(prefix="replay-", dir=a.keep)
    res = {"dir": tmp, "trace": trace, "spec": tr.get("spec"), "request": f"{tr['request']['method']} {tr['request']['path']}",
           "route": tr.get("route") or f"{tr['request']['method']} ?", "action": tr.get("action", ""), **res0}
    err = None if worker else load(files, os.path.join(tmp, "pre"), tr["pre"], keys, tmp, "pre") or load(files, os.path.join(tmp, "post"), tr["post"], keys, tmp, "post")
    if err:
        res["error"] = "load: " + err[-600:]
        return res
    q, req = tr["request"], request_of(tr, a)
    form = f"(bytes.hex (replay.run d {req}))"
    if worker:
        chain = lambda rows: functools.reduce(lambda acc, t: f"(rl.{t} {acc} {pstr(rows[t])})", [t for t in rows if rows[t]], '(new rp.st (db-empty) "")')
        v, err, res["exec"] = worker.ask(f"(bytes.hex (rp.trace {chain(tr['pre'])} {chain(tr['post'])} {req}))")
        if not v or not v.startswith('"'):
            res.pop("exec")  # a form that failed may have stopped before recording what it ran
            res["error"] = "query: " + err.strip()[-2000:]
            return res
        out = bytes.fromhex(v.strip('"')).decode("utf-8", "replace")
        if out.startswith("E"):
            res["error"] = "load: " + out[1:][-600:]
            return res
        out, _, dump = out[1:].partition("\n\x01\n")
        rails_post = tables_of(dump)
    else:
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
    rs = dict(tr["response"])
    pure_post, rails_dump = tables_of(rest), rails_post
    ploc = next((l.split(":", 1)[1].strip() for l in headers.split("\r\n") if l.lower().startswith("location:")), None)
    rloc = rs["headers"].get("location")
    if a.fresh_uuids or a.fresh_re:
        rx = re.compile("|".join(([UUID.pattern] if a.fresh_uuids else []) + a.fresh_re))
        known = set(m.group(0) for m in rx.finditer(json.dumps(tr["pre"]) + json.dumps(q)))
        # Location after the body, so a one-time token or state in a redirect is named too
        (rs["body"], rloc), rails_post = (lambda v: (v[0].split("\0"), v[1]))(fresh(rs["body"].replace("\0", "") + "\0" + (rloc or ""), rails_post, known, rx))
        (body, ploc), pure_post = (lambda v: (v[0].split("\0"), v[1]))(fresh(body.replace("\0", "") + "\0" + (ploc or ""), pure_post, known, rx))
    if int(status) != rs["status"]:
        diffs.append(f"status: Rails {rs['status']}, Pure {status}")
    if rloc and ploc != rloc and not (ploc and rloc.endswith(ploc)):
        diffs.append(f"location: Rails {rloc}, Pure {ploc}")
    if a.drop_re:
        rx = re.compile("|".join(a.drop_re))
        rs["body"], body = rx.sub("", rs["body"]), rx.sub("", body)
    if a.html_loose:
        rs["body"], body = loose(rs["body"]), loose(body)
    if a.root_attr:
        roots = [root_of(b, a.root_attr) for b in (rs["body"], body)]
        if all(roots):
            rs["body"], body = roots
    try:
        ign = {j.split("@", 1)[1] if "@$" in j else j for j in a.ignore_json if "@$" not in j or re.search(j.split("@", 1)[0], res["route"])}
        jdiff(json.loads(rs["body"]), json.loads(body), "$", ign, diffs)
    except ValueError:
        if rs["body"].strip() != body.strip():
            rb, pb = rs["body"].strip(), body.strip()
            at = next((i for i in range(min(len(rb), len(pb))) if rb[i] != pb[i]), min(len(rb), len(pb)))
            at = max(0, at - 30)  # from just before the first difference
            diffs.append(f"body at {at}: Rails {rb[at:at + 80]!r}, Pure {pb[at:at + 80]!r}")
    diffs += rowdiff(cols, rails_post, pure_post, set(a.ignore_col), ("Rails", "Pure"))
    diffs += [f"{t} (no table in the port): Rails writes it" for t in missing]
    raw = {t: [l for l in v.split("\n") if l] for t, v in tr["post"].items()}
    res["fidelity"] = rowdiff(cols, raw, rails_dump, set(), ("Postgres", "load+dump"))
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
    ap.add_argument("--ignore-json", action="append", default=[], help="a body path not compared, e.g. $.gym.updated_at; ROUTE_REGEX@PATH only on matching routes")
    ap.add_argument("--ignore-col", action="append", default=[], help="TABLE.COLUMN not compared")
    ap.add_argument("--alias", action="append", default=[], help="OLD=NEW: read OLD in Rails' responses and rows as NEW (a setting that differs on purpose, such as an account id kept out of the repository)")
    ap.add_argument("--spec-header", action="append", default=[], help="SPEC_REGEX=NAME: VALUE: add that request header to traces whose spec (file:line and description) matches, for an adapter to mirror a stub that example had")
    ap.add_argument("--drop-re", action="append", default=[], metavar="REGEX", help="remove matches from both bodies before comparing: a part one side leaves out on purpose (e.g. a menu item for a feature not ported)")
    ap.add_argument("--fresh-re", action="append", default=[], metavar="REGEX", help="like --fresh-uuids for other random tokens both apps make (e.g. 'manual_[0-9a-f]{16}(?![0-9a-f])')")
    ap.add_argument("--fresh-uuids", action="store_true", help="a UUID neither the request nor the rows before it hold (a random one both apps make) is compared by where it first appears, not by value")
    ap.add_argument("--html-loose", action="store_true", help="compare HTML pages without the white space, attribute order and void-tag slashes a browser ignores")
    ap.add_argument("--root-attr", action="append", default=[], metavar="ATTR", help="when both pages have an element with the last of these attributes, compare only these attributes of it, JSON values as JSON (e.g. data-react-class, data-props)")
    ap.add_argument("--keep", help="keep each trace's databases under this directory")
    ap.add_argument("--session-cookie", default="_crux_app_session", help="the old app's session cookie, not passed on")
    ap.add_argument("--json", action="store_true", help="one JSON summary on stdout")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1, help="traces replayed at once")
    ap.add_argument("--route", help="only traces whose recorded route (e.g. 'GET /api/climbs/:id') matches this regex")
    ap.add_argument("--trace-sql", help="the export the traces were recorded with (RECORD_SQL), when --sql leaves columns out (railsschema.py --drop)")
    ap.add_argument("--key", action="append", default=[], metavar="NAME=FILE", help="another key the app holds (pure --key), such as a Rails verifier key from tools/railskey.py; repeatable")
    ap.add_argument("--lockbox", help="the recording's LOCKBOX_MASTER_KEY (hex), so encrypted columns load; a random key otherwise")
    ap.add_argument("--per-trace", action="store_true", help="the old way: two pure load and two pure query processes per trace, rows in database directories (about 20x slower; adds pure load's table validation pass)")
    ap.add_argument("--one-process", action="store_true", help="the default (kept so scripts that pass it still work)")
    ap.add_argument("--all", action="store_true", help="replay every trace, not only those a change can affect")
    ap.add_argument("--by-route", action="store_true", help="a table of routes instead of one line per trace: traces, same, "
                    "and the most common differences with indexes and ids folded")
    a = ap.parse_args()
    a.one_process = not a.per_trace
    if subprocess.run(["make", "-q", "build/pure"], cwd=ROOT, capture_output=True).returncode == 1:  # a stale compiler (after a pull) replays another program
        print("build/pure is older than its sources: make", file=sys.stderr, flush=True)
        subprocess.run(["make", "all"], cwd=ROOT, stdout=sys.stderr, check=True)
    cols = columns(a.sql)
    a.trace_cols = columns(a.trace_sql) if a.trace_sql else {}
    files = files_of(a.app)
    kd = tempfile.mkdtemp(prefix="replay-keys-")
    keys = []
    for name in ("fields", "lockbox", "session"):
        p = os.path.join(kd, name)
        open(p, "w").write(a.lockbox if name == "lockbox" and a.lockbox else secrets.token_hex(32))
        keys += ["--key", f"{name}={p}"]
    for k in a.key:
        keys += ["--key", k]
    traces = sorted(t for x in a.traces for t in (glob.glob(os.path.join(x, "**", "*.json"), recursive=True) if os.path.isdir(x) else [x]))
    if a.route:
        rx = re.compile(a.route)
        traces = [t for t in traces if rx.search(json.load(open(t, encoding="utf-8")).get("route", ""))]

    # what a recorded result depends on besides its own definitions: the compiler, every record and contract (the
    # traced definitions are compared by shallow hash, which names types without their layout), this tool, the
    # schema export and the options that change a comparison
    if a.one_process:
        gen = os.path.join(kd, "rp.pure")
        src = "".join(open(f, encoding="utf-8").read() for f in files)
        load_t = sorted(t for t in cols if f"(def load.{t} " in src)
        open(gen, "w").write(helpers(load_t))
        files = files + [gen]
    sh = [l.split(" ", 2) for l in subprocess.run([PURE, "shallow", *files], capture_output=True, text=True, check=True).stdout.split("\n") if l]
    cur = {x[2]: x[0] for x in sh}
    ctx = h(json.dumps([h(open(PURE, "rb").read()), sorted(x[2] + " " + x[0] for x in sh if x[1] == "r"),
                        h(open(__file__, "rb").read()), h(open(a.sql, "rb").read()), h(open(a.trace_sql, "rb").read()) if a.trace_sql else "", a.ignore_json, a.ignore_col, a.alias,
                        a.lockbox, [k.split("=", 1)[0] + "=" + h(open(k.split("=", 1)[1], "rb").read()) for k in a.key], a.session_cookie, a.one_process, a.fresh_uuids, a.spec_header, a.fresh_re, a.root_attr, a.html_loose, a.drop_re]).encode())
    cpath = os.path.join(ROOT, "build", "replay", "cache.json")
    try:
        cache = json.load(open(cpath)) if not a.all else {}
    except (OSError, ValueError):
        cache = {}
    cache = {k: v for k, v in cache.items() if v.get("ctx") == ctx}
    reused = [0]

    def one(t):
        try:
            th = h(trace_text(t, a).encode())
            c = cache.get(th)
            if c and all(cur.get(n) == x for n, x in c["x"].items()):
                reused[0] += 1
                return dict(c["res"], trace=t)
            if a.one_process:
                w = pool.get()
                try:
                    r = run(t, a, cols, files, keys, w)
                finally:
                    pool.put(w)
            else:
                r = run(t, a, cols, files, keys)
        except Exception as e:  # a malformed trace is reported, not fatal
            r = {"trace": t, "request": "?", "route": "?", "spec": "", "error": f"replay: {e}", "dir": None}
        # a result is kept when every process it ran recorded what it executed: a query that failed may have stopped
        # before writing its line, so only a load error (each load writes first) is kept beside a clean run
        if (r.get("dir") or "exec" in r) and (not r.get("error") or r["error"].startswith("load:")):
            try:
                ex = r.pop("exec") if "exec" in r else open(os.path.join(r["dir"], "exec")).read()
                x = {l[2:].split(" ", 1)[1]: l[2:].split(" ", 1)[0] for l in ex.split("\n") if l.startswith("X ")}
                cache[r["thash"]] = {"ctx": ctx, "x": x, "res": {k: v for k, v in r.items() if k not in ("dir", "trace")}}
            except OSError:
                pass
        r.pop("exec", None)
        if not a.keep and r.get("dir"):
            shutil.rmtree(r["dir"], ignore_errors=True)
        r.pop("dir", None)
        return r
    pool = queue.Queue()
    if a.one_process:
        need = [t for t in traces if not (lambda c: c and all(cur.get(n) == x for n, x in c["x"].items()))(cache.get(h(trace_text(t, a).encode())))]
        for k in range(min(max(1, a.jobs), len(need))):
            pool.put(Worker(files, keys, tempfile.mkdtemp(prefix="replay-w-", dir=kd), load_t[0]))
    with ThreadPoolExecutor(max(1, a.jobs)) as ex:
        results = list(ex.map(one, traces))
    while not pool.empty():
        w = pool.get()
        w.p.stdin.close()
        w.p.wait()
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
            print(f"{os.path.relpath(r['trace'], os.path.dirname(os.path.dirname(r['trace'])))} {r['request']}: {mark}   ({r['spec']})")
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
