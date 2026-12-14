#!/usr/bin/env python3
"""Replay exchanges recorded from a Rails app's own specs (tools/parity/record.rb) against a Pure port, and report,
route by route, where the port answers the same and where it does not (docs/parity.md).

    python3 -I tools/parity/replay.py CONFIG CORPUS_DIR [--only ROUTE_PREFIX]... [--limit N] [--json OUT] [--show N]

CONFIG is a JSON file (apps/crux/parity.json is Crux's):
  files      the port's .pure files, in load order
  schema_sh  the export script tools/railsschema.py wrote: its \\copy lines name each table's columns, its pure load
             line names each table's row function
  keys       {"NAME": "zero32" | PATH}: keys for pure load and pure serve (zero32: 32 zero bytes, a test key such as
             the specs' Lockbox master key "00...0")
  serve      the arguments after `pure serve FILES` (ENTRY and flags), with {db} and {port}
  sign_in    a path template that signs the replaying client in as {uid} (a development-only route)
  host       the Host header to send (the specs' www.example.com becomes this)
  same_now_s seconds within which two timestamps both made "now" count as the same (default 5)
  same_text  [[REGEX, REPLACEMENT], ...] applied to every string on both sides before comparing: settings that differ
             between the recording's environment and the replay's on purpose (an image host and its account), never
             behaviour

For each exchange: the recorded `before` tables are loaded into a new database through the port's own row functions
(`pure load`), the port is served on it, the client signs in as the spec's viewer, sends the recorded request, and
compares the answer: status, media type, Location, and the body (JSON as values: ids of rows the request created are
mapped to the ids the port gave its rows; timestamps made during the request on both sides count as equal; HTML and
other bodies as text).  Then the tables the request changed are compared row by row between the port's database and
the recorded `after`, both read through the same row functions (`pure query`).  Each exchange ends as
  same       status, body and changed rows all match
  differs    the port answers but something differs (the first differences are shown)
  missing    the port has no route for it (404 where Rails answered otherwise)
  unloadable the recorded state could not be loaded (a row the port's tables refuse)
"""
import base64, json, os, re, shutil, signal, socket, subprocess, sys, tempfile, time, urllib.parse
from collections import Counter, defaultdict

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PURE = os.path.join(ROOT, 'build', 'pure')
TS = re.compile(r'^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d+)?(Z|[+-]\d\d:?\d\d)$')

def parse_schema(path):
    cols, fns = {}, {}
    for line in open(path):
        m = re.match(r'\\copy \(SELECT (.*) FROM "(\w+)" ORDER BY', line)
        if m: cols[m.group(2)] = re.findall(r'"(\w+)"', m.group(1))
        m = re.search(r'--rows (\S+)=(\w+)\.copy', line)
        if m: fns[m.group(2)] = m.group(1)
    return cols, fns

def reorder(rec, want):
    """Recorded COPY text (all columns) -> the port's columns in its order; a column it lacks is NULL."""
    if not rec or not rec.get('copy'): return ''
    have = rec['columns']; idx = [have.index(c) if c in have else -1 for c in want]
    out = []
    for line in rec['copy'].split('\n'):
        if line == '': continue
        f = line.split('\t'); out.append('\t'.join(f[i] if i >= 0 else '\\N' for i in idx))
    return '\n'.join(out) + ('\n' if out else '')

def free_port():
    s = socket.socket(); s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close(); return p

class Port:
    def __init__(self, cfg, tmp):
        self.cfg = cfg; self.files = [os.path.join(ROOT, f) for f in cfg['files']]
        self.cols, self.fns = parse_schema(os.path.join(ROOT, cfg['schema_sh']))
        self.keys = {}
        for name, v in cfg.get('keys', {}).items():
            p = os.path.join(tmp, name + '.key')
            open(p, 'wb').write(b'\0' * 32 if v == 'zero32' else open(v, 'rb').read()); self.keys[name] = p
        self.keyargs = sum((['--key', '%s=%s' % kv] for kv in self.keys.items()), [])

    def load(self, tables, d):
        args = []
        for t, cols in self.cols.items():
            p = os.path.join(d, t + '.copy'); open(p, 'w').write(reorder(tables.get(t), cols))
            args += ['--rows', '%s=%s' % (self.fns[t], p)]
        r = subprocess.run([PURE, 'load'] + self.files + ['--db', os.path.join(d, 'db')] + self.keyargs + args,
                           capture_output=True, text=True, cwd=ROOT)
        return r.returncode == 0, r.stdout + r.stderr

    def rows(self, db, table, ids):
        """Rows of one table by id, as the port reads them: {id: {field: text}}."""
        if not ids: return {}
        exprs = ['(%s.get d %d)' % (table, i) for i in ids] + ['(%s.count d)' % table]
        r = subprocess.run([PURE, 'query'] + self.files + ['--db', db] + self.keyargs + exprs, capture_output=True, text=True, cwd=ROOT)
        lines = r.stdout.strip().split('\n')
        out = {}
        for i, l in zip(ids, lines):
            out[i] = dict(re.findall(r'([\w-]+)=("(?:\\.|[^"\\])*"|[^ )]+)', l))
        out['count'] = lines[-1] if lines else ''
        return out

def http(port, method, path, headers, body, cookie):
    h = {k: v for k, v in headers.items()}
    if cookie: h['Cookie'] = cookie
    s = socket.create_connection(('127.0.0.1', port), timeout=20)
    req = '%s %s HTTP/1.1\r\n' % (method, path) + ''.join('%s: %s\r\n' % kv for kv in h.items())
    req += 'Content-Length: %d\r\nConnection: close\r\n\r\n' % len(body)
    s.sendall(req.encode() + body)
    data = b''
    while True:
        c = s.recv(65536)
        if not c: break
        data += c
    s.close()
    head, _, rest = data.partition(b'\r\n\r\n')
    lines = head.decode('latin-1').split('\r\n')
    status = int(lines[0].split()[1]) if lines and len(lines[0].split()) > 1 else 0
    hs = {}
    for l in lines[1:]:
        k, _, v = l.partition(':'); hs.setdefault(k.strip().lower(), []).append(v.strip())
    if 'chunked' in ','.join(hs.get('transfer-encoding', [])):
        out = b''
        while rest:
            n, _, rest = rest.partition(b'\r\n'); n = int(n.split(b';')[0], 16)
            if n == 0: break
            out += rest[:n]; rest = rest[n + 2:]
        rest = out
    return status, hs, rest

def headers_of(rec, host):
    out = {}
    for k, v in rec['headers'].items():
        if k in ('CONTENT_LENGTH', 'HTTP_COOKIE', 'HTTP_HOST'): continue
        name = 'Content-Type' if k == 'CONTENT_TYPE' else '-'.join(w.capitalize() for w in k[5:].split('_'))
        out[name] = v.replace('www.example.com', host)
    out['Host'] = host
    return out

def body_of(rec):
    return base64.b64decode(rec['base64']) if 'base64' in rec else rec.get('text', '').encode()

def is_now(v, now, slack):
    try:
        t = time.mktime(time.strptime(v[:19], '%Y-%m-%dT%H:%M:%S')) - time.timezone
    except ValueError:
        return False
    return abs(t - now) <= slack

class Diff:
    def __init__(self): self.items = []
    def add(self, where, rails, pure):
        if len(self.items) < 8: self.items.append('%s: rails %s, pure %s' % (where, json.dumps(rails)[:120], json.dumps(pure)[:120]))
        else: self.items.append(None)

REWRITES = []

def compare(a, b, path, d, ids, rnow, pnow, slack):
    if isinstance(a, dict) and isinstance(b, dict):
        for k in a:
            if k not in b: d.add(path + '.' + k, a[k], '(absent)')
            else: compare(a[k], b[k], path + '.' + k, d, ids, rnow, pnow, slack)
        for k in b:
            if k not in a: d.add(path + '.' + k, '(absent)', b[k])
    elif isinstance(a, list) and isinstance(b, list):
        if len(a) != len(b): d.add(path + '.length', len(a), len(b))
        for i, (x, y) in enumerate(zip(a, b)): compare(x, y, '%s[%d]' % (path, i), d, ids, rnow, pnow, slack)
    elif isinstance(a, str) and isinstance(b, str) and REWRITES and a != b and rewrite(a) == rewrite(b):
        pass
    elif isinstance(a, str) and isinstance(b, str) and TS.match(a) and TS.match(b):
        if a != b and not (is_now(a, rnow, slack) and is_now(b, pnow, slack)): d.add(path, a, b)
    elif isinstance(a, int) and not isinstance(a, bool) and a in ids:
        if ids[a] != b: d.add(path, a, b)
    elif a != b or type(a) != type(b):
        d.add(path, a, b)

def same_cell(f, a, b, inv, rnow, pnow, slack):
    """Two cells of a changed row that differ only as the request's own ids and times: a reference to a row the request
    made (the port's id maps back to Rails'), or two timestamps (epoch milliseconds) each made at its side's "now"."""
    if not (a.lstrip('-').isdigit() and b.lstrip('-').isdigit()): return False
    x, y = int(a), int(b)
    if f.endswith('_id') and inv.get(y) == x: return True
    return 10**12 < x < 10**13 and abs(x - rnow * 1000) <= slack * 1000 and abs(y - pnow * 1000) <= slack * 1000

def rewrite(s):
    for rx, rep in REWRITES: s = rx.sub(rep, s)
    return s

def new_ids(e):
    """Rows the request created, by table: Rails' ids (in id order) -> the ids the port gives (1 + the largest before)."""
    m = {}
    for t, rec in e['after'].items():
        if 'id' not in rec.get('columns', []): continue
        i = rec['columns'].index('id')
        after = sorted(int(l.split('\t')[i]) for l in rec['copy'].split('\n') if l)
        b = e['before'].get(t)
        before = set()
        if b:
            j = b['columns'].index('id'); before = {int(l.split('\t')[j]) for l in b['copy'].split('\n') if l}
        nxt = max(before | {0}) + 1
        for x in after:
            if x not in before: m[x] = nxt; nxt += 1
    return m

def replay(port, cfg, e, tmp, slack):
    d = tempfile.mkdtemp(dir=tmp)
    try:
        ok, msg = port.load(e['before'], d)
        if not ok: return 'unloadable', [msg.strip().split('\n')[-1][:200]]
        p = free_port(); db = os.path.join(d, 'db')
        args = [a.replace('{db}', db).replace('{port}', str(p)) for a in cfg['serve']]
        srv = subprocess.Popen([PURE, 'serve'] + port.files + args + port.keyargs, cwd=ROOT,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        try:
            for _ in range(200):
                try: socket.create_connection(('127.0.0.1', p), timeout=0.2).close(); break
                except OSError: time.sleep(0.02)
            cookie = ''
            uid = e['viewer']['after'] or e['viewer']['before']
            if uid and cfg.get('sign_in'):
                st, hs, _ = http(p, 'GET', cfg['sign_in'].replace('{uid}', str(uid)), {'Host': cfg['host']}, b'', '')
                cookie = '; '.join(c.split(';')[0] for c in hs.get('set-cookie', []))
            q = e['request']; path = q['path'] + ('?' + q['query'] if q['query'] else '')
            pnow = time.time()
            st, hs, body = http(p, q['method'], path, headers_of(q, cfg['host']), body_of(q), cookie)
        finally:
            srv.send_signal(signal.SIGTERM)
            try: srv.wait(10)
            except subprocess.TimeoutExpired: srv.kill()
        r = e['response']; diff = Diff(); rnow = time.mktime(time.strptime(e['now'][:19], '%Y-%m-%dT%H:%M:%S')) - time.timezone
        if st == 404 and r['status'] != 404: return 'missing', []
        if st != r['status']: diff.add('status', r['status'], st)
        rtype = r['headers'].get('Content-Type', r['headers'].get('content-type', '')).split(';')[0].strip()
        ptype = (hs.get('content-type') or [''])[0].split(';')[0].strip()
        if rtype != ptype: diff.add('content-type', rtype, ptype)
        loc = r['headers'].get('Location') or r['headers'].get('location')
        if loc and urllib.parse.urlsplit(loc).path != urllib.parse.urlsplit((hs.get('location') or [''])[0]).path:
            diff.add('location', loc, (hs.get('location') or [''])[0])
        ids = new_ids(e); rb = body_of(r)
        if rtype == 'application/json':
            try: compare(json.loads(rb or b'null'), json.loads(body or b'null'), '$', diff, ids, rnow, pnow, slack)
            except ValueError: diff.add('body', rb[:80].decode('utf8', 'replace'), body[:80].decode('utf8', 'replace'))
        elif rb != body and rtype not in ('text/html',):
            diff.add('body', rb[:80].decode('utf8', 'replace'), body[:80].decode('utf8', 'replace'))
        # the tables the request changed, row by row, both sides read through the port's row functions
        changed = {t: rec for t, rec in e['after'].items() if t in port.cols}
        if changed:
            want = dict(e['before']); want.update(changed)
            d2 = tempfile.mkdtemp(dir=tmp); ok2, _ = port.load(want, d2)
            if ok2:
                inv = {v: k for k, v in ids.items()}
                for t, rec in changed.items():
                    cols = rec['columns']; i = cols.index('id') if 'id' in cols else -1
                    if i < 0: continue
                    rids = sorted(int(l.split('\t')[i]) for l in rec['copy'].split('\n') if l)
                    exp = port.rows(os.path.join(d2, 'db'), t, rids)
                    got = port.rows(db, t, [ids.get(x, x) for x in rids])
                    if exp.get('count') != got.get('count'): diff.add(t + '.count', exp.get('count'), got.get('count'))
                    for x in rids:
                        a, b = exp.get(x, {}), got.get(ids.get(x, x), {})
                        for f in a:
                            if f in ('id', 'created_at', 'updated_at'): continue
                            if a[f] != b.get(f) and not same_cell(f, a[f], b.get(f, ''), inv, rnow, pnow, slack):
                                diff.add('%s[%d].%s' % (t, x, f), a[f], b.get(f))
        items = diff.items
        return ('same' if not items else 'differs'), [i for i in items if i]
    finally:
        shutil.rmtree(d, ignore_errors=True)

def main():
    a = sys.argv[1:]
    if len(a) < 2: sys.exit(__doc__)
    cfg = json.load(open(a[0])); corpus = a[1]
    only = [a[i + 1] for i, x in enumerate(a) if x == '--only']
    limit = int(a[a.index('--limit') + 1]) if '--limit' in a else 0
    show = int(a[a.index('--show') + 1]) if '--show' in a else 3
    out = a[a.index('--json') + 1] if '--json' in a else None
    slack = cfg.get('same_now_s', 5)
    REWRITES.extend((re.compile(a), b) for a, b in cfg.get('same_text', []))
    tmp = tempfile.mkdtemp(); port = Port(cfg, tmp)
    exs = []
    for f in sorted(os.listdir(corpus)):
        if f.endswith('.jsonl'):
            for line in open(os.path.join(corpus, f)):
                e = json.loads(line)
                if not only or any((e['route'] or '').startswith(o) for o in only): exs.append(e)
    if limit: exs = exs[:limit]
    by_route = defaultdict(Counter); shown = Counter(); results = []
    for n, e in enumerate(exs):
        verdict, notes = replay(port, cfg, e, tmp, slack)
        route = e['route'] or '(no route)'; by_route[route][verdict] += 1
        results.append({'example': e['example']['location'], 'seq': e['seq'], 'route': route, 'verdict': verdict, 'notes': notes})
        if verdict in ('differs', 'unloadable') and shown[route] < show:
            shown[route] += 1
            print('%s %s %s %s\n  %s' % (verdict, route, e['request']['method'], e['request']['path'], '\n  '.join(notes) or '-'))
        print('\r%d/%d' % (n + 1, len(exs)), end='', file=sys.stderr, flush=True)
    print(file=sys.stderr)
    total = Counter()
    for r, c in sorted(by_route.items()): total.update(c)
    print('\nroutes: %d; exchanges: %d; %s' % (len(by_route), len(exs), ', '.join('%s %d' % kv for kv in sorted(total.items()))))
    print('routes where every exchange is the same: %d' % sum(1 for c in by_route.values() if set(c) == {'same'}))
    if out: json.dump({'routes': {r: dict(c) for r, c in by_route.items()}, 'exchanges': results}, open(out, 'w'), indent=1)
    shutil.rmtree(tmp, ignore_errors=True)

if __name__ == '__main__':
    main()
