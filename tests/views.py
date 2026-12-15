#!/usr/bin/env python3
"""Cached views are exact (docs/caching.md): two feed servers, one caching (2 workers) and one not (--cache-mb 0), get
the same random sequence of writes (posts, deletes, follows, unfollows by three users) and reads (post pages and
timelines of every user, several page sizes and cursors); every read must answer the same on both, timestamps aside.
A stale page served by the cache is a difference.  usage: python3 tests/views.py [STEPS] [SEED]"""
import json, os, random, shutil, socket, subprocess, sys, tempfile, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def req(port, method, path, body=b'', tok=None):
    h = {'Authorization': 'Bearer ' + tok} if tok else {}
    r = urllib.request.Request(f'http://127.0.0.1:{port}{path}', data=body if method not in ('GET', 'DELETE') else None, method=method, headers=h)
    try:
        with urllib.request.urlopen(r) as f: return f.status, f.read()
    except urllib.error.HTTPError as e: return e.code, e.read()


def strip(b):
    try: v = json.loads(b)
    except ValueError: return b
    def go(x):
        if isinstance(x, dict): return {k: go(y) for k, y in x.items() if k not in ('at', 'created_at', 'token')}
        if isinstance(x, list): return [go(y) for y in x]
        return x
    return go(v)


def start(d, port, mb):
    key = os.path.join(d, 'k')
    if not os.path.exists(key): open(key, 'wb').write(b'k' * 64)
    feed = os.path.join(ROOT, 'examples/app/feed.pure'); loads = open(feed).readline()[len('; load: '):].split()
    p = subprocess.Popen([os.path.join(ROOT, 'build/pure'), 'serve', *loads, feed, 'main', '--frame', 'live.framer', '--trap', 'live.trap', '--push', 'push',
                          '--port', str(port), '--health-port', str(port + 1), '--db', os.path.join(d, f'db{mb}'), '--workers', '2', '--key', 'session=' + key,
                          '--cache-mb', str(mb)], cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(200):
        try: socket.create_connection(('127.0.0.1', port)).close(); return p
        except OSError: time.sleep(0.05)
    sys.exit('server did not start')


def hits(port):
    n = 0
    for _ in range(6):
        s = socket.create_connection(('127.0.0.1', port)); s.sendall(b'x'); s.shutdown(socket.SHUT_WR); b = b''
        while True:
            k = s.recv(65536)
            if not k: break
            b += k
        w = b.split()
        n = max(n, int(w[w.index(b'cache-hits') + 1]) if b'cache-hits' in w else 0)
    return n


def main():
    steps = int(sys.argv[1]) if len(sys.argv) > 1 else 600; rng = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 7)
    d = tempfile.mkdtemp(prefix='views-'); A, B = 8470, 8472; sa, sb = start(d, A, 64), start(d, B, 0); bad = 0
    try:
        tok = {}
        for u in ('ada', 'bob', 'cy'):
            body = f'name={u}&email={u}%40example.com&password=hunter222'.encode(); s1, b1 = req(A, 'POST', '/signup', body); s2, b2 = req(B, 'POST', '/signup', body)
            assert s1 == s2 == 201; tok[u] = (json.loads(b1)['token'], json.loads(b2)['token'])
        pids = []
        for i in range(steps):
            u = rng.choice(('ada', 'bob', 'cy')); k = rng.random()
            if k < 0.25: op = ('POST', '/posts', f'post {i} by {u} <&>'.encode(), u)
            elif k < 0.32 and pids: op = ('DELETE', f'/posts/{rng.choice(pids)}', b'', u)
            elif k < 0.38: op = (rng.choice(('POST', 'DELETE')), f'/follow/{rng.choice(("ada", "bob", "cy"))}', b'', u)
            elif k < 0.7: op = ('GET', f'/users/{rng.choice(("ada", "bob", "cy"))}/posts?limit={rng.choice((3, 20))}' + (f'&before={rng.randint(1, i + 2)}' if rng.random() < 0.3 else ''), b'', None)
            else: op = ('GET', f'/feed?limit={rng.choice((3, 20))}' + (f'&before={rng.randint(1, i + 2)}' if rng.random() < 0.3 else ''), b'', u)
            m, path, body, who = op
            r1 = req(A, m, path, body, who and tok[who][0]); r2 = req(B, m, path, body, who and tok[who][1])
            if m == 'POST' and path == '/posts' and r1[0] == 201: pids.append(json.loads(r1[1])['id'])
            if r1[0] != r2[0] or strip(r1[1]) != strip(r2[1]):
                bad += 1; print(f'step {i}: {m} {path} as {who}: cached {r1[0]} {r1[1][:200]!r}\n  uncached {r2[0]} {r2[1][:200]!r}')
        h = hits(A + 1)
        print(f'{steps} steps, {bad} differences, cache-hits {h} (busiest worker)')
        if bad or not h: sys.exit(1)
    finally:
        sa.terminate(); sb.terminate(); sa.wait(); sb.wait(); shutil.rmtree(d, ignore_errors=True)


if __name__ == '__main__': main()
