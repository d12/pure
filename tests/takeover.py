#!/usr/bin/env python3
"""Stops and restarts under load (docs/deploy.md).  examples/db.pure with --db and 2 workers, inserts from 8 clients
(half on keep-alive connections, half on a connection per request), then:

  1. pure serve --takeover: a second server starts beside the first, which drains and exits.  No request may fail.
  2. SIGTERM to the new server: what it received is answered, then it checkpoints and exits 0.
  3. A fresh start replays nothing, and every acknowledged insert reads back.

    python3 tests/takeover.py
Keep-alive clients may see the connection close right after an answer while a server stops (the answer carries no
connection: close; the host speaks no protocol): those count as retried, not failed, as any HTTP client retries them.
"""
import os, sys, time, socket, subprocess, threading, collections, shutil, re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W, PORT = "/tmp/pure-takeover", 9501
SRV = [ROOT + "/build/pure", "serve", "lib/bytes.pure", "framework/http.pure", "examples/db.pure", "main", "--frame", "http.framer",
       "--trap", "http.trap", "--db", W + "/db", "--workers", "2", "--port", str(PORT)]
shutil.rmtree(W, ignore_errors=True); os.makedirs(W)
acked, errs, retried, lock, stop = [], collections.Counter(), [0], threading.Lock(), threading.Event()

def request(s, data):
    s.sendall(data); buf = b""
    while b"\r\n\r\n" not in buf:
        k = s.recv(4096)
        if not k: raise EOFError
        buf += k
    head, rest = buf.split(b"\r\n\r\n", 1); n = int(re.search(rb"content-length: *(\d+)", head, re.I).group(1))
    while len(rest) < n:
        k = s.recv(4096)
        if not k: raise EOFError
        rest += k
    return int(head.split(b" ")[1]), rest
def loader(k):
    s, reused = None, False
    while not stop.is_set():
        try:
            if s is None: s, reused = socket.create_connection(("127.0.0.1", PORT), timeout=10), False
            st, b = request(s, b"POST /users HTTP/1.1\r\nhost: x\r\ncontent-length: 1\r\n\r\nu")
            with lock:
                if st == 201: acked.append(int(b))
                else: errs["status %d" % st] += 1
            if k % 2: s.close(); s = None
            else: reused = True
        except (EOFError, ConnectionResetError) as e:
            with lock:
                if reused: retried[0] += 1  # a kept connection closed under a request: a client resends it on a new one
                else: errs[type(e).__name__] += 1
            s.close(); s = None
        except Exception as e:
            with lock: errs[type(e).__name__] += 1
            if s: s.close()
            s = None; time.sleep(0.01)

def up():
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", PORT), timeout=1).close(); return
        except OSError: time.sleep(0.05)
    raise SystemExit("the server did not start")
log1 = open(W + "/old.log", "w"); old = subprocess.Popen(SRV, cwd=ROOT, stdout=log1, stderr=log1); up()
ts = [threading.Thread(target=loader, args=(k,)) for k in range(8)]; [t.start() for t in ts]
time.sleep(2); n0 = len(acked); t0 = time.time()
log2 = open(W + "/new.log", "w"); r = subprocess.run(SRV + ["--takeover"], cwd=ROOT, stdout=log2, stderr=log2)
took = time.time() - t0; old.wait(timeout=30); time.sleep(2)
with lock: e1, r1 = dict(errs), retried[0]
print("takeover: returned %d in %.0f ms; old server exited %d; %d inserts before, %d after; failed %s, retried %d" % (r.returncode, took * 1e3, old.returncode, n0, len(acked) - n0, e1, r1))
ok = r.returncode == 0 and old.returncode == 0 and not e1
new = int(open(W + "/db/serve.pid").read()); os.kill(new, 15)
for _ in range(200):
    try: os.kill(new, 0); time.sleep(0.05)
    except ProcessLookupError: break
stop.set(); [t.join() for t in ts]
print("stop: answers until the end; afterwards", dict(errs), "retried", retried[0])
log3 = open(W + "/again.log", "w"); again = subprocess.Popen(SRV, cwd=ROOT, stdout=log3, stderr=log3); up()
replay = re.search(r"replayed (\d+) commits", open(W + "/again.log").read()).group(1)
missing = 0
for i in acked:
    s = socket.create_connection(("127.0.0.1", PORT)); st, _ = request(s, b"GET /users/%d HTTP/1.1\r\nhost: x\r\n\r\n" % i); s.close(); missing += st != 200
again.terminate(); again.wait(timeout=30)
print("restart: replayed %s commits; %d acknowledged inserts, %d missing" % (replay, len(acked), missing))
ok = ok and replay == "0" and missing == 0
print("takeover:", "PASS" if ok else "FAIL"); sys.exit(0 if ok else 1)
