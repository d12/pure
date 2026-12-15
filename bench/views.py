#!/usr/bin/env python3
"""Cached views on the feed app (docs/caching.md): requests/s of the post pages with and without caching, read-only
and with a writer committing meanwhile, on a durable database, 2 workers, bench/http_load.c (keep-alive, one request
in flight per connection).  Server and load generator share the machine, so absolute numbers are a floor.

usage: python3 bench/views.py [--secs S] [--conns C] [--feed FILE] [--cache-mb N ...]
  --feed: another version of the feed app (e.g. main's, to compare with fragment caching only)
"""
import argparse, json, os, shutil, socket, subprocess, sys, tempfile, threading, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BODY = ('He said "<b>hi</b>" & left\\ été ' * 8)[:270]  # escape-heavy, as in docs/caching.md


def req(port, method, path, body=b'', hdr=None):
    r = urllib.request.Request(f'http://127.0.0.1:{port}{path}', data=body if method != 'GET' else None, method=method, headers=hdr or {})
    try:
        with urllib.request.urlopen(r) as f: return f.status, f.read()
    except urllib.error.HTTPError as e: return e.code, e.read()


def health(hport):
    out = []
    for _ in range(4):  # one line per worker that answers; ask a few times
        s = socket.create_connection(('127.0.0.1', hport)); s.sendall(b'x'); s.shutdown(socket.SHUT_WR)
        b = b''
        while True:
            k = s.recv(65536)
            if not k: break
            b += k
        out.append(b.decode())
    return out


def stat(lines, name):
    tot = {}
    for l in lines:
        w = l.split(); d = dict(zip(w[::2], w[1::2])) if False else {}
        for i, x in enumerate(w[:-1]):
            if x == 'worker': wk = w[i + 1]
        for i, x in enumerate(w[:-1]):
            if x == name: tot[wk] = int(w[i + 1])
    return sum(tot.values())


def load(port, path, conns, secs, header=None):
    env = dict(os.environ)
    if header: env['HEADER'] = header
    o = subprocess.run([os.path.join(ROOT, 'build/http_load'), str(port), path, str(conns), str(secs)], capture_output=True, text=True, env=env).stdout.strip()
    rps = float(o.split('= ')[1].split(' req/s')[0]); p50 = float(o.split('p50 ')[1].split(' us')[0]); p99 = float(o.split('p99 ')[1].split(' us')[0])
    bad = int(o.split('non-200 ')[1].split(',')[0])
    return rps, p50, p99, bad


def writer(port, token, stop, n):
    while not stop.is_set():
        req(port, 'POST', '/posts', BODY.encode(), {'Authorization': 'Bearer ' + token}); n[0] += 1
        time.sleep(0.01)


def run(feed, cache_mb, args, port):
    d = tempfile.mkdtemp(prefix='views-'); key = os.path.join(d, 'k'); open(key, 'wb').write(os.urandom(64))
    loads = open(feed).readline()[len('; load: '):].split()
    cmd = [os.path.join(ROOT, 'build/pure'), 'serve', *loads, feed, 'main', '--frame', 'live.framer', '--trap', 'live.trap', '--push', 'push',
           '--port', str(port), '--health-port', str(port + 1), '--db', os.path.join(d, 'db'), '--workers', '2', '--key', 'session=' + key, '--cache-mb', str(cache_mb)]
    srv = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(200):
            try: socket.create_connection(('127.0.0.1', port)).close(); break
            except OSError: time.sleep(0.05)
        tok = {}
        for u in ('ada', 'bob', 'cy'):
            s, b = req(port, 'POST', '/signup', f'name={u}&email={u}%40example.com&password=hunter222'.encode())
            assert s == 201, (s, b); tok[u] = json.loads(b)['token']
        assert req(port, 'POST', '/follow/ada', b'', {'Authorization': 'Bearer ' + tok['bob']})[0] in (200, 201, 204)
        for _ in range(20): assert req(port, 'POST', '/posts', BODY.encode(), {'Authorization': 'Bearer ' + tok['ada']})[0] == 201
        res = {}
        page, feedp = '/users/ada/posts?limit=20', '/feed?limit=20'
        res['page'] = load(port, page, args.conns, args.secs)
        res['feed'] = load(port, feedp, args.conns, args.secs, 'Authorization: Bearer ' + tok['bob'])
        for who in ('cy', 'ada'):  # cy's posts are outside ada's page; ada's own posts change it
            stop = threading.Event(); n = [0]; t = threading.Thread(target=writer, args=(port, tok[who], stop, n)); t.start()
            r = load(port, page, args.conns, args.secs); stop.set(); t.join()
            res[f'page+{who}-writes'] = r + (n[0] / args.secs,)
        h = health(port + 1)
        res['health'] = {k: stat(h, k) for k in ('cache-hits', 'cache-misses', 'cache-stale', 'cache-carried')}
        return res
    finally:
        srv.terminate(); srv.wait(); shutil.rmtree(d, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(); ap.add_argument('--secs', type=int, default=3); ap.add_argument('--conns', type=int, default=16)
    ap.add_argument('--feed', default=os.path.join(ROOT, 'examples/app/feed.pure')); ap.add_argument('--cache-mb', type=int, nargs='*', default=[0, 64])
    ap.add_argument('--port', type=int, default=8390)
    a = ap.parse_args()
    if not os.path.exists(os.path.join(ROOT, 'build/http_load')):
        subprocess.run(['cc', '-O2', '-pthread', '-o', os.path.join(ROOT, 'build/http_load'), os.path.join(ROOT, 'bench/http_load.c')], check=True)
    for mb in a.cache_mb:
        r = run(os.path.abspath(a.feed), mb, a, a.port); a.port += 2
        print(f'# {os.path.relpath(a.feed, ROOT)} --cache-mb {mb}')
        for k, v in r.items():
            if k == 'health': print(f'  {k}: {v}'); continue
            extra = f', writer {v[4]:.0f} commits/s' if len(v) > 4 else ''
            print(f'  {k:18s} {v[0]:8.0f} req/s  p50 {v[1] / 1000:.2f} ms  p99 {v[2] / 1000:.2f} ms  non-200 {v[3]}{extra}')
        sys.stdout.flush()


if __name__ == '__main__': main()
