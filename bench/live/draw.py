#!/usr/bin/env python3
"""Room fan-out on Pure Draw (apps/excalidraw) under pure serve: N WebSocket clients subscribe to one room, one more
puts P batches of E elements; reports how long until every client holds every batch, and the server's CPU time.
Each put notifies the room, and every subscriber's push reads the elements after its cursor (xv.since): with
cached views (docs/caching.md) subscribers at the same cursor share one read per worker.
Then J more clients join the room from the start (a page load each), the whole room in their first frame.
usage: python3 bench/live/draw.py [N] [P] [E] [J] [--cache-mb MB...]"""
import json, os, selectors, shutil, socket, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def mask(p):
    k = os.urandom(4); n = len(p)
    hdr = bytes([0x81, 0x80 | n]) if n < 126 else bytes([0x81, 0x80 | 126]) + n.to_bytes(2, 'big') if n < 65536 else bytes([0x81, 0x80 | 127]) + n.to_bytes(8, 'big')
    return hdr + k + bytes(b ^ k[i % 4] for i, b in enumerate(p))


class Ws:
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port)); self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.s.sendall(f'GET /live HTTP/1.1\r\nhost: 127.0.0.1:{port}\r\norigin: http://127.0.0.1:{port}\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-version: 13\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n'.encode())
        b = b''
        while b'\r\n\r\n' not in b: b += self.s.recv(65536)
        assert b.startswith(b'HTTP/1.1 101'), b[:200]
        self.buf = b.split(b'\r\n\r\n', 1)[1]; self.upto = 0; self.s.setblocking(False)

    def send(self, obj): self.s.setblocking(True); self.s.sendall(mask(json.dumps(obj).encode())); self.s.setblocking(False)

    def frames(self):
        try:
            k = self.s.recv(1 << 20)
            if k: self.buf += k
        except BlockingIOError: pass
        out = []
        while len(self.buf) >= 2:
            n = self.buf[1] & 127; o = 2
            if n == 126: n = int.from_bytes(self.buf[2:4], 'big'); o = 4
            elif n == 127: n = int.from_bytes(self.buf[2:10], 'big'); o = 10
            if len(self.buf) < o + n: break
            out.append(self.buf[o:o + n]); self.buf = self.buf[o + n:]
        for f in out:
            try: m = json.loads(f)
            except ValueError: continue
            if isinstance(m, dict) and 'upto' in m: self.upto = max(self.upto, m['upto'])
        return out


def el(i, ver):
    f = [f'e{i}', '0', str(10 * i), '-20', '30', '40', '#e03131', 'transparent', '0', '2', '1', '100', '20', '77', str(ver), '-5', '0', str(i + 1), '', '']
    return '\t'.join(f) + '\t0' * 7 + '\t\t0' + '\t' * 6


def cpu(pid):  # utime+stime of the server and its workers, in seconds
    t = 0
    for p in [pid] + [int(x) for x in subprocess.run(['pgrep', '-P', str(pid)], capture_output=True, text=True).stdout.split()]:
        try: w = open(f'/proc/{p}/stat').read().rsplit(')', 1)[1].split(); t += int(w[11]) + int(w[12])
        except OSError: pass
    return t / os.sysconf('SC_CLK_TCK')


def run(n, puts, ne, mb, port, joins):
    d = tempfile.mkdtemp(prefix='draw-')
    files = subprocess.run(['sh', 'apps/excalidraw/build.sh', '--files'], cwd=ROOT, capture_output=True, text=True).stdout.split()
    srv = subprocess.Popen([os.path.join(ROOT, 'build/pure'), 'serve', *files, 'xv.main', '--frame', 'live.framer', '--trap', 'live.trap', '--push', 'xv.push',
                            '--port', str(port), '--db', os.path.join(d, 'db'), '--workers', '2', '--cache-mb', str(mb)], cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(200):
            try: socket.create_connection(('127.0.0.1', port)).close(); break
            except OSError: time.sleep(0.05)
        subs = [Ws(port) for _ in range(n)]
        for s in subs: s.send({'command': 'subscribe', 'channel': 'room', 'room': 'bench', 'after': 0})
        w = Ws(port); w.send({'command': 'subscribe', 'channel': 'room', 'room': 'bench', 'after': 0})
        time.sleep(0.3)
        for s in subs + [w]: s.frames()
        c0 = cpu(srv.pid); t0 = time.time(); target = 0
        for p in range(puts):
            w.send({'command': 'put', 'channel': 'room', 'room': 'bench', 'els': ''.join(el(p * ne + i, 1) + '\n' for i in range(ne))}); target += ne
            while w.upto < target: w.frames()
        while min(s.upto for s in subs) < target:
            for s in subs: s.frames()
            if time.time() - t0 > 60: sys.exit(f'stuck: min upto {min(s.upto for s in subs)} of {target}')
        el_ = time.time() - t0; time.sleep(0.2); c = cpu(srv.pid) - c0
        # joins: the room now holds puts*ne elements; J more clients open the page and subscribe from the start
        c1 = cpu(srv.pid); t1 = time.time(); js = []
        for _ in range(joins):
            j = Ws(port); j.send({'command': 'subscribe', 'channel': 'room', 'room': 'bench', 'after': 0}); js.append(j)
        while min(j.upto for j in js) < target:
            for j in js: j.frames()
            if time.time() - t1 > 60: sys.exit('joins stuck')
        return el_, c, time.time() - t1, cpu(srv.pid) - c1
    finally:
        srv.terminate(); srv.wait(); shutil.rmtree(d, ignore_errors=True)


def main():
    a = sys.argv[1:]; mbs = [0, 64]
    if '--cache-mb' in a: i = a.index('--cache-mb'); mbs = [int(x) for x in a[i + 1:]]; a = a[:i]
    n, puts, ne, joins = (int(x) for x in (a + ['200', '100', '5', '200'][len(a):]))
    port = 8520
    for mb in mbs:
        t, c, tj, cj = run(n, puts, ne, mb, port, joins); port += 1
        print(f'--cache-mb {mb:3d}: {n} subscribers, {puts} puts of {ne} elements: all delivered in {t:.2f} s, server CPU {c:.2f} s; '
              f'{joins} joins of the {puts * ne}-element room: {tj:.2f} s, server CPU {cj:.2f} s')


if __name__ == '__main__': main()
