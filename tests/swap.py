#!/usr/bin/env python3
"""Instant deploys and rollbacks with `pure serve --swap` (docs/deploy-aws.md).

A server with 3 workers and a database runs a release through a link (APP -> releases/A), under keep-alive load from 8
clients.  Then, without a new process:

  1. APP -> releases/B (one string changed), SIGHUP: every worker answers with B; the health port says `swap ok` and
     version B.  No request fails, and no answer after the swap comes from A.
  2. APP -> releases/C (a type error), SIGHUP: refused; the health port says `swap rejected`; B keeps answering.
  3. APP -> releases/A (the rollback), SIGHUP: A answers again; its code comes from the code cache.

    python3 tests/swap.py
"""
import os, sys, time, socket, subprocess, threading, collections, shutil, re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
W, PORT, HP = "/tmp/pure-swap", 9531, 9532
shutil.rmtree(W, ignore_errors=True); os.makedirs(W + "/releases")
src = open(ROOT + "/framework/examples/web.pure", newline="").read()
def release(name, body):
    d = W + "/releases/" + name; os.makedirs(d)
    for f, t in (("/lib/bytes.pure", "/1-bytes.pure"), ("/framework/http.pure", "/2-http.pure")): open(d + t, "w", newline="").write(open(ROOT + f, newline="").read().replace("; load:", "; was load:"))
    open(d + "/3-app.pure", "w", newline="").write(body.replace("; load:", "; was load:"))
    return d
release("A", src); release("B", src.replace('"Welcome to Pure\\n"', '"Welcome to Pure, B\\n"'))
release("C", src.replace('(text 200 "Welcome to Pure\\n")', '(text "x" "Welcome to Pure\\n")'))
def point(name):
    os.symlink(W + "/releases/" + name, W + "/app.new"); os.replace(W + "/app.new", W + "/app")
point("A")
def version(name): return subprocess.check_output([ROOT + "/build/pure", "version"] + sorted(W + "/releases/%s/%s" % (name, f) for f in os.listdir(W + "/releases/" + name))).decode().strip()
VA, VB, VC = version("A"), version("B"), version("C")
FILES = [W + "/app/1-bytes.pure", W + "/app/2-http.pure", W + "/app/3-app.pure"]
SRV = [ROOT + "/build/pure", "serve"] + FILES + ["main", "--frame", "http.framer", "--trap", "http.trap", "--db", W + "/db",
       "--workers", "3", "--port", str(PORT), "--health-port", str(HP), "--swap"]
seen, errs, lock, stop = collections.Counter(), collections.Counter(), threading.Lock(), threading.Event()
phase = ["A"]; late = collections.Counter()  # answers from an older release after the swap was confirmed

def request(s):
    s.sendall(b"GET / HTTP/1.1\r\nhost: x\r\n\r\n"); buf = b""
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
def loader():
    s = None
    while not stop.is_set():
        try:
            if s is None: s = socket.create_connection(("127.0.0.1", PORT), timeout=10)
            p = phase[0]; st, b = request(s); r = "B" if b"B" in b else "A"
            if phase[0] is not p: p = "-"  # the phase changed while this request was in flight
            with lock:
                if st != 200: errs["status %d" % st] += 1
                seen[r] += 1
                if p in "AB" and r != p: late[p + " got " + r] += 1
        except Exception as e:
            with lock: errs[type(e).__name__] += 1
            if s: s.close()
            s = None; time.sleep(0.01)
def health():
    s = socket.create_connection(("127.0.0.1", HP), timeout=2); s.sendall(b"\n"); s.shutdown(socket.SHUT_WR); b = b""
    while True:
        k = s.recv(4096)
        if not k: break
        b += k
    s.close(); return b.decode()
def wait(v, state):
    t0 = time.time()
    while time.time() - t0 < 5:
        h = health()
        if ("version " + v) in h and (" swap " + state) in h: return (time.time() - t0) * 1e3
        time.sleep(0.0005)
    raise SystemExit("FAIL: no 'version %s ... swap %s' within 5 s: %s" % (v, state, health()))

log = open(W + "/serve.log", "w"); srv = subprocess.Popen(SRV, cwd=ROOT, stdout=log, stderr=log)
for _ in range(200):
    try: health(); break
    except OSError:
        if srv.poll() is not None: raise SystemExit("FAIL: the server did not start: " + open(W + "/serve.log").read())
        time.sleep(0.05)
ths = [threading.Thread(target=loader) for _ in range(8)]
for t in ths: t.start()
time.sleep(1); fails = []
def check(c, what):
    print(("ok   " if c else "FAIL ") + what)
    if not c: fails.append(what)

phase[0] = "-"; point("B"); t0 = time.time(); srv.send_signal(1); ms = wait(VB, "ok"); phase[0] = "B"
check(True, "swap to B confirmed by the health port %.1f ms after SIGHUP" % ((time.time() - t0) * 1e3))
time.sleep(1)
phase[0] = "-"; point("C"); srv.send_signal(1); wait(VB, "rejected"); phase[0] = "B"
check(True, "C (a type error) refused: health says swap rejected, version still B")
time.sleep(1)
phase[0] = "-"; point("A"); t0 = time.time(); srv.send_signal(1); wait(VA, "ok"); phase[0] = "A"
check(True, "rollback to A confirmed %.1f ms after SIGHUP" % ((time.time() - t0) * 1e3))
time.sleep(1); stop.set()
for t in ths: t.join()
srv.terminate(); srv.wait(timeout=20); log.close()
out = open(W + "/serve.log").read()
check(not errs, "no failed request (%d answers: %s) %s" % (sum(seen.values()), dict(seen), dict(errs)))
check(not late, "no answer from the old release once the swap was confirmed %s" % dict(late))
check(srv.returncode == 0, "the server stopped cleanly")
print("\n".join(l for l in out.splitlines() if "reloaded" in l or "rejected" in l))
sys.exit(1 if fails else 0)
