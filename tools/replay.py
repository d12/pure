#!/usr/bin/env python3
"""Replays traces recorded from a Rails app (tools/railsrecord.rb) through a Pure port and says where they differ.

  python3 tools/replay.py --sql crux-app-pure/schema.sh --app crux-app-pure/replay.pure TRACE.json|DIR... [--json] [--keep DIR]
      [--ignore-json PATH]... [--ignore-col TABLE.COLUMN]...

Traces are JSON files, directories of them, or one pack (tools/replaypack.py: a repository can hold a whole suite in a
few MB).  For each trace, in one long-lived `pure calls` process per core:
  1. the rows before the request go through the port's row functions into a database value;
  2. the request runs through the port (its adapter's replay.run: framework/replay.pure), at the trace's clock, as the
     trace's user, and the port answers its response and every table after it (dump.all);
  3. the rows Rails left are loaded and dumped the same way, so both sides pass through the same readers;
  4. compared: the status, Location, the body (as JSON when both are JSON: key order is not compared), and every row of
     every table, by column.  Separately, the rows Rails left are compared with their own dump: a difference there is
     the row mapping losing something (fidelity), not behaviour.  An answer whose hash the pack holds as a known match
     needs no comparison.
A trace is replayed only when its result could have changed (--all replays everything): each answer comes with the
definitions it depends on, and a rerun reuses the result while the trace, the compiler, the options and every one of
those definitions' shallow hashes are the same (the rule `pure test` selects by).  Results are kept in --cache FILE.
Exit status 0 when every trace matches.  docs/porting-equivalence.md has the method.
"""
import argparse, base64, glob, hashlib, html, json, lzma, multiprocessing, multiprocessing.connection, os, queue, re, secrets, shutil, struct, subprocess, sys, tempfile, threading, zlib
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
    ix = [have.index(c) if c in have else -1 for c in want]  # a column the app gained since: NULL
    return "".join("\t".join(f[i] if i >= 0 else "\\N" for i in ix) + "\n" for f in (l.split("\t") for l in text.split("\n") if l))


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
    r = subprocess.run([PURE, "load", *files, "--db", db, *keys, *rows], capture_output=True, text=True)
    if r.returncode != 0:
        return (r.stdout + r.stderr).strip()
    return None


def query(files, db, keys, form):
    r = subprocess.run([PURE, "query", *files, "--db", db, *keys, form], capture_output=True, text=True)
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
    ts = sorted(cols)
    out.append("(def rl.any (i (s rp.st) (text bytes)) rp.st (if " + " ".join(f"(== i {i}) (rl.{t} s text)" for i, t in enumerate(ts)) + " s))")
    # rp.case reads one input of `pure calls` (case_of): u32-prefixed strings, then three lists of tables (in both
    # states, before only, after only), so rows the request left alone are loaded once
    out.append("""(rec rp.in (s rp.st) (at int))
(def rp.u32 ((x bytes) at) (bin.le x at 4))
(def rp.str ((x bytes) k) bytes (let at (for i 0 k a 0 (+ (+ a 4) (rp.u32 x a))) (bytes.slice x (+ at 4) (+ (+ at 4) (rp.u32 x at)))))
(def rp.rows ((x bytes) at (s rp.st)) rp.in (for i 0 (rp.u32 x at) r (new rp.in s (+ at 4))
  (lets a (. rp.in at r) e (+ (+ a 8) (rp.u32 x (+ a 4))) (new rp.in (rl.any (rp.u32 x a) (. rp.in s r) (bytes.slice x (+ a 8) e)) e))))
(def rp.case ((x bytes)) bytes
  (lets at (for i 0 7 a 0 (+ (+ a 4) (rp.u32 x a))) base (rp.rows x at (new rp.st (db-empty) "")) pre (rp.rows x (. rp.in at base) (. rp.in s base)) post (rp.rows x (. rp.in at pre) (. rp.in s base))
        bad (bytes.concat (. rp.st bad (. rp.in s pre)) (. rp.st bad (. rp.in s post)))
    (if (> (len bad) 0) (bytes.concat "E" bad)
      (bytes.cat3 "O" (replay.run (. rp.st d (. rp.in s pre)) (new replay.req (rp.str x 0) (rp.str x 1) (rp.str x 2) (rp.str x 3) (rp.str x 4) (bytes.parse-int (rp.str x 5)) (bytes.parse-int (rp.str x 6))))
        (bytes.concat "\\n\\x01\\n" (dump.all (. rp.st d (. rp.in s post))))))))""")
    return "\n".join(out) + "\n"


u32 = struct.Struct("<I")
lp = lambda x: u32.pack(len(x)) + x


def frame_of(tr, a, load_t):
    """the trace as one input of rp.case: the request's strings, then the tables both states hold, those only before and
    those only after (as [index, rows]), so the rows a request left alone load once"""
    out = [lp(x if isinstance(x, bytes) else x.encode()) for x in request_parts(tr, a)]
    both, pre, post = [], [], []
    for i, t in enumerate(load_t):
        x, y = tr["pre"].get(t, ""), tr["post"].get(t, "")
        if x == y:
            both += [(i, x)] if x else []
        else:
            pre += [(i, x)] if x else []
            post += [(i, y)] if y else []
    for l in (both, pre, post):
        out.append(u32.pack(len(l)))
        out += [u32.pack(i) + lp(x.encode()) for i, x in l]
    return b"".join(out)


class Calls:
    """one `pure calls` process over rp.case (src/calls.c)"""
    def __init__(self, files, keys, d):
        self.err = open(os.path.join(d, f"stderr{os.getpid()}"), "w+")
        self.p = subprocess.Popen([PURE, "calls", *files, *keys, "rp.case"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err, bufsize=1 << 20)
        self.names = self.frame().decode().split("\n")[:-1] if self.p.stdout.peek(1) else None
        if self.names is None:
            self.err.seek(0)
            raise SystemExit("replay: " + self.err.read()[-2000:])

    def get(self, n):
        x = self.p.stdout.read(n)
        if len(x) != n:
            raise SystemExit("replay: pure calls stopped")
        return x

    def frame(self):
        return self.get(u32.unpack(self.get(4))[0])

    def answer(self):
        """(answer or None after a trap, the names it depends on as a bit set, stderr)"""
        ok = self.get(1) == b"\1"
        out = self.frame()
        used = self.frame()
        err = ""
        if not ok:
            self.err.seek(0)
            err = self.err.read()[-2000:]
        return (out if ok else None), used, err


def bodies(pack):
    return pack.removesuffix(".xz") + ".bodies.xz"


def body_of(name, a):
    """the response body Rails gave a packed trace, from the pack's second file (read whole, once, when first needed)"""
    pack, _, line = name.rpartition(":")
    if pack not in a.bodies:
        with lzma.open(bodies(next(x for x in a.traces if os.path.basename(x) == pack)), "rt", encoding="utf-8") as f:
            a.bodies[pack] = f.readlines()
    return json.loads(a.bodies[pack][int(line) - 2])


def sources(a):
    """(name, text) of every trace: a .json file, the .json files under a directory, or a pack (tools/replaypack.py: a
    line of settings, then one trace a line, xz), whose traces are named PACK:LINE"""
    for x in a.traces:
        if x.endswith(".xz"):
            with lzma.open(x, "rt", encoding="utf-8") as f:
                a.trace_cols = json.loads(next(f))["cols"]
                yield from ((f"{os.path.basename(x)}:{i}", l) for i, l in enumerate(f, 2))
        else:
            for t in sorted(glob.glob(os.path.join(x, "**", "*.json"), recursive=True)) if os.path.isdir(x) else [x]:
                yield t, open(t, encoding="utf-8").read()


def trace_text(text, a):
    """the trace as replayed: --alias applied (the cache keys this text)"""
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


def request_parts(tr, a):
    """the trace's request as replay.req's fields: method, path, query, headers, body, now, viewer"""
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
    return [q["method"], q["path"], q["query"], hdr, body, str(int(tr["now_ms"])), str(int(tr["viewer"] or -1))]


def request_of(tr, a):
    """the same as a Pure (new replay.req ...) form"""
    p = request_parts(tr, a)
    return "(new replay.req " + " ".join(pstr(x) for x in p[:5]) + f" {p[5]} {p[6]})"


def read(name, text, a, cols):
    """the trace ready to replay, its result so far, and the tables Rails wrote that the port lacks"""
    tr = json.loads(text)
    # a trace may hold every table of the old app (RECORD_SQL of the whole schema); the port loads the ones it has, and a
    # write to one it lacks is reported, since it is behaviour the port cannot show yet
    if "wrote" in tr:  # from a pack: only tables with rows, and after the request only those it changed
        tr["post"] = {**tr["pre"], **tr["post"]}
        missing = tr["wrote"]
    else:
        missing = sorted(t for t in tr["pre"] if t not in cols and tr["pre"][t] != tr["post"].get(t, ""))
    for side in ("pre", "post"):  # recorded with more columns than the port keeps (--drop): keep the port's, by name
        tr[side] = {t: project(v, a.trace_cols.get(t), cols[t]) for t, v in tr[side].items() if t in cols}
    return tr, {"trace": name, "spec": tr.get("spec"), "request": f"{tr['request']['method']} {tr['request']['path']}",
                "route": tr.get("route") or f"{tr['request']['method']} ?", "action": tr.get("action", "")}, missing


def run_alone(name, text, a, cols, files, keys):
    """--per-trace: `pure load` both states into directories, then `pure query`"""
    tr, res, missing = read(name, text, a, cols)
    res["dir"] = tmp = tempfile.mkdtemp(prefix="replay-", dir=a.keep)
    err = load(files, os.path.join(tmp, "pre"), tr["pre"], keys, tmp, "pre") or load(files, os.path.join(tmp, "post"), tr["post"], keys, tmp, "post")
    if err:
        return dict(res, error="load: " + err[-600:])
    try:
        out = query(files, os.path.join(tmp, "pre"), keys, f"(bytes.hex (replay.run d {request_of(tr, a)}))")
        return judge(tr, res, missing, out, query(files, os.path.join(tmp, "post"), keys, "(bytes.hex (dump.all d))"), a, cols)
    except RuntimeError as e:
        return dict(res, error="query: " + str(e))
    finally:
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)


def worker(todo, a, cols, files, keys, load_t, kd, conn):
    """one process: a `pure calls` answering the traces todo [(index, name, text, known)] while a thread feeds it; sends
    [index, result, bit set].  known: {hash of an answer: its result}, so an answer judged before isn't compared again"""
    c = Calls(files, keys, kd)
    conn.send(c.names)
    ready = queue.Queue(64)  # traces read and sent, waiting for their answers

    def feed():
        for i, name, text, known in todo:
            try:
                t = read(name, text, a, cols)
                f = frame_of(t[0], a, load_t)
            except Exception as e:  # a malformed trace is reported, not fatal
                ready.put((i, name, e, None))
                continue
            ready.put((i, name, t, known))
            c.p.stdin.write(lp(f))
            c.p.stdin.flush()
        c.p.stdin.close()
    threading.Thread(target=feed, daemon=True).start()
    for _ in todo:
        i, name, t, known = ready.get()
        if isinstance(t, Exception):
            conn.send((i, {"trace": name, "request": "?", "route": "?", "spec": "", "error": f"replay: {t}"}, None))
            continue
        out, used, err = c.answer()
        res = t[1]
        if out is None:
            conn.send((i, dict(res, error="query: " + err.strip()), None))  # it may have stopped before running all it depends on
            continue
        oh = h(out)
        if oh in known or oh == t[0].get("out"):  # t's own: the answer that was the same when the trace was packed
            conn.send((i, dict(known.get(oh) or dict(res, kind="same", diffs=[], out=oh), trace=name), used))
            continue
        out = out.decode("utf-8", "replace")
        if out.startswith("E"):
            res["error"] = "load: " + out[1:][-600:]
        else:
            run, _, dump = out[1:].partition("\n\x01\n")
            try:
                res = judge(t[0], res, t[2], run, dump, a, cols)
            except Exception as e:
                res["error"] = f"replay: {e}"
        conn.send((i, dict(res, out=oh), used))
    c.p.wait()
    conn.close()


def judge(tr, res, missing, out, dump, a, cols):
    """the port's answer (replay.out) and the rows Rails left, loaded and dumped, against the trace"""
    if tr["response"]["body"] is None:
        tr["response"]["body"] = body_of(res["trace"], a)
    q, rails_post = tr["request"], tables_of(dump)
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
    lossy = rowdiff(cols, raw, rails_dump, set(), ("Postgres", "load+dump"))
    res["fidelity"] = sorted({f"{d.split(' ')[0]}.{d.split(':')[0].rsplit('.', 1)[-1]}" for d in lossy if "." in d.split(":")[0]})  # TABLE.COLUMN: rows repeat across thousands of traces
    res["diffs"] = diffs
    # why it differs, for the summary: the port does not answer the route, or it answers it differently
    res["kind"] = ("same" if not diffs else "not ported" if int(status) == 404 and rs["status"] != 404 and body.strip() in ('{"errors":["Not found"]}', '')
                   else "differs")
    return res


class Cache:
    """Results kept between runs.  defs: the "HASH NAME" lines ever depended on; each trace (by its text's hash) has its last two
    results, each with a bit set over defs.  A result holds while every line in its set is still a definition of the
    program, so one test of the stale lines' bits decides it."""
    def __init__(self, path, ctx, bin):
        self.path, self.ctx, self.bin, self.defs, self.by, self.known = path, ctx, bin, [], {}, {}
        try:
            with open(path, "rb") as f:
                head = json.loads(zlib.decompress(f.read(u32.unpack(f.read(4))[0])))
                if head["ctx"] == ctx:
                    raw, prev, w = zlib.decompress(f.read()), 0, head["width"]
                    for k, (th, res) in enumerate(head["results"]):  # each set is stored as its difference from the one before
                        prev ^= int.from_bytes(raw[k * w:(k + 1) * w], "little")
                        self.by.setdefault(th, []).append((prev, res))
                    self.defs = head["defs"]
        except (OSError, ValueError, KeyError, struct.error, zlib.error):
            self.defs, self.by = [], {}
        for th, rs in self.by.items():
            self.known[th] = {r["out"]: r for _, r in rs}  # what comparing these answers said, whatever compiler gave them
        if self.defs and head["bin"] != bin:  # another compiler may answer otherwise: every trace runs again
            self.defs, self.by = [], {}
        self.at = {d: i for i, d in enumerate(self.defs)}

    def take(self, cur):
        """{trace hash: result} for the results that still hold under cur, the program's "HASH NAME" lines"""
        stale = sum(1 << i for i, d in enumerate(self.defs) if d not in cur)
        return {th: next(r for m, r in rs if not m & stale) for th, rs in self.by.items() if any(not m & stale for m, _ in rs)}

    def table(self, names):
        """how a bit set over names becomes one over defs: None when they are the same lines"""
        if not self.defs:
            self.defs, self.at = list(names), {d: i for i, d in enumerate(names)}
        if self.defs == names:
            return None
        for d in names:
            if d not in self.at:
                self.at[d] = len(self.defs)
                self.defs.append(d)
        return [self.at[d] for d in names]

    def put(self, th, res, used, to):
        m = int.from_bytes(used, "little")
        if to is not None:
            b = bytearray(len(self.defs) // 8 + 1)
            for i, x in enumerate(used):
                while x:
                    j = to[8 * i + (x & -x).bit_length() - 1]
                    b[j >> 3] |= 1 << (j & 7)
                    x &= x - 1
            m = int.from_bytes(b, "little")
        self.by[th] = [(m, res)] + [(n, r) for n, r in self.by.get(th, []) if r["out"] != res["out"]][:1]

    def save(self, live):
        rows = [(th, r, m) for th in live for m, r in self.by.get(th, [])]
        w, prev, raw = len(self.defs) // 8 + 1, 0, bytearray()
        for _, _, m in rows:
            raw += (m ^ prev).to_bytes(w, "little")
            prev = m
        head = zlib.compress(json.dumps({"ctx": self.ctx, "bin": self.bin, "width": w, "defs": self.defs, "results": [[th, r] for th, r, _ in rows]}, separators=(",", ":")).encode(), 6)
        os.makedirs(os.path.dirname(os.path.abspath(self.path)), exist_ok=True)
        with open(self.path + ".tmp", "wb") as f:
            f.write(u32.pack(len(head)) + head + zlib.compress(bytes(raw), 6))
        os.replace(self.path + ".tmp", self.path)


def replay_all(traces, a, cols, files, keys, kd):
    # what a result depends on besides the definitions it used and the compiler: this tool, the schema export and the
    # options that change a comparison
    gen = os.path.join(kd, "rp.pure")
    src = "".join(open(f, encoding="utf-8").read() for f in files)
    load_t = sorted(t for t in cols if f"(def load.{t} " in src)
    open(gen, "w").write(helpers(load_t))
    files = files + [gen]
    fh = lambda p: h(open(p, "rb").read())
    ctx = h(json.dumps([fh(__file__), fh(a.sql), sorted(a.trace_cols.items()), a.ignore_json, a.ignore_col, a.lockbox,
                        [k.split("=", 1)[0] + "=" + fh(k.split("=", 1)[1]) for k in a.key], a.session_cookie, a.fresh_uuids, a.spec_header, a.fresh_re, a.root_attr, a.html_loose, a.drop_re]).encode())
    cache = Cache(a.cache, ctx, fh(PURE))
    sh = subprocess.run([PURE, "shallow", *files], capture_output=True, text=True)
    if sh.returncode:
        sys.exit("replay: " + sh.stderr[-2000:])
    hold = {} if a.all else cache.take({l[:33] + l[35:] for l in sh.stdout.split("\n") if l})
    keys_of = [h(t.encode()) for _, t in traces]
    results, todo = [None] * len(traces), []
    for i, (n, t) in enumerate(traces):
        r = hold.get(keys_of[i])
        if r:
            results[i] = dict(r, trace=n)
        else:
            todo.append((i, n, t, cache.known.get(keys_of[i], {})))
    procs, to = {}, None
    for k in range(min(max(1, a.jobs), (len(todo) + 19) // 20)):
        here, there = multiprocessing.Pipe(False)
        p = multiprocessing.Process(target=worker, args=(todo[k::max(1, min(a.jobs, (len(todo) + 19) // 20))], a, cols, files, keys, load_t, kd, there))
        p.start()
        there.close()
        procs[here] = [p, None]
    live = list(procs)
    while live:
        for c in multiprocessing.connection.wait(live):
            try:
                m = c.recv()
            except EOFError:
                live.remove(c)
                procs[c][0].join()
                if procs[c][0].exitcode:
                    sys.exit("replay: a worker stopped")
                continue
            if isinstance(m, list):  # the same program in every worker: the same lines
                procs[c][1] = m
                to = cache.table(m)
                continue
            i, r, used = m
            results[i] = r
            if used is not None and "out" in r:
                cache.put(keys_of[i], {k: v for k, v in r.items() if k != "trace"}, used, to)
    if todo or len(cache.by) > len(traces):
        if len(cache.defs) > 3 * len(sh.stdout.split("\n")):
            cache.by, cache.defs = {}, []  # mostly lines of programs long gone: start again
        cache.save(dict.fromkeys(keys_of) if not a.route else dict.fromkeys(list(cache.by)))
    print(f"replay: {len(todo)} traces replayed, {len(traces) - len(todo)} reused (nothing they ran changed)", file=sys.stderr)
    return results


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter, fromfile_prefix_chars="@")
    ap.convert_arg_line_to_args = lambda l: [l] if l.strip() and not l.startswith("#") else []
    ap.add_argument("traces", nargs="+", help="trace files, directories of them, or packs (tools/replaypack.py); @FILE: more arguments, one a line, # for a comment")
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
    ap.add_argument("--skip", action="append", default=[], metavar="SPEC_REGEX", help="leave out traces whose spec (file:line and description) matches: the port differs there on purpose")
    ap.add_argument("--trace-sql", help="the export the traces were recorded with (RECORD_SQL), when --sql leaves columns out (railsschema.py --drop)")
    ap.add_argument("--key", action="append", default=[], metavar="NAME=FILE", help="another key the app holds (pure --key), such as a Rails verifier key from tools/railskey.py; repeatable")
    ap.add_argument("--lockbox", help="the recording's LOCKBOX_MASTER_KEY (hex), so encrypted columns load; a random key otherwise")
    ap.add_argument("--per-trace", action="store_true", help="the old way: two pure load and two pure query processes per trace, rows in database directories (about 20x slower; adds pure load's table validation pass)")
    ap.add_argument("--one-process", action="store_true", help=argparse.SUPPRESS)  # the default's old name
    ap.add_argument("--cache", default=os.path.join(os.environ["PURE_CACHE"], "replay") if os.environ.get("PURE_CACHE", "off") != "off" else os.path.join(ROOT, "build", "replay", "cache"),
                    help="where results are kept between runs (default $PURE_CACHE/replay, which ci/github saves, or build/replay/cache)")
    ap.add_argument("--all", action="store_true", help="replay every trace, not only those a change can affect")
    ap.add_argument("--by-route", action="store_true", help="a table of routes instead of one line per trace: traces, same, "
                    "and the most common differences with indexes and ids folded")
    a = ap.parse_args()
    a.bodies = {}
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
    traces = [(n, trace_text(t, a)) for n, t in sources(a) if '"request":' in t]  # a job or mail trace is tools/replaywork.py's
    if a.route:
        rx = re.compile(a.route)
        traces = [(n, t) for n, t in traces if rx.search(json.loads(t).get("route", ""))]
    if a.skip:
        rx = re.compile("|".join(f"(?:{x})" for x in a.skip))
        spec = re.compile(r'"spec": ?"((?:[^"\\]|\\.)*)"')  # read from the text: parsing every trace costs a warm run half its time
        traces = [(n, t) for n, t in traces if not rx.search((spec.search(t) or [""] * 2)[1])]
    if a.per_trace:
        with ThreadPoolExecutor(max(1, a.jobs)) as ex:
            results = list(ex.map(lambda t: run_alone(*t, a, cols, files, keys), traces))
    else:
        results = replay_all(traces, a, cols, files, keys, kd)
    shutil.rmtree(kd, ignore_errors=True)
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
        lossy = sorted({c for r in results for c in r.get("fidelity", [])})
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
