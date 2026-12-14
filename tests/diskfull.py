#!/usr/bin/env python3
"""A full disk under pure serve --db (docs/deploy.md, "A full disk"): writes answer 503, reads go on, writes resume once
there is room, and a restart recovers every acknowledged write.  Needs root (a 160 MB tmpfs at /tmp/pure-diskfull)."""
import os, socket, subprocess, sys, time
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__))); W, PORT = "/tmp/pure-diskfull", 9611
SRV = [ROOT + "/build/pure", "serve", "lib/bytes.pure", "framework/http.pure", "examples/db.pure", "main", "--frame", "http.framer",
       "--trap", "http.trap", "--db", W + "/db", "--workers", "2", "--port", str(PORT)]
os.makedirs(W, exist_ok=True)
if subprocess.run(["mountpoint", "-q", W]).returncode: subprocess.run(["mount", "-t", "tmpfs", "-o", "size=160m", "tmpfs", W], check=True)
def req(m, p, body=b""):
    for _ in range(100):
        try: s = socket.create_connection(("127.0.0.1", PORT), timeout=30); break
        except OSError: time.sleep(0.05)
    s.sendall(b"%s %s HTTP/1.1\r\nhost: x\r\nconnection: close\r\ncontent-length: %d\r\n\r\n" % (m, p, len(body)) + body); buf = b""
    while True:
        k = s.recv(65536)
        if not k: break
        buf += k
    s.close(); head, _, rest = buf.partition(b"\r\n\r\n"); return int(head.split(b" ")[1]), rest
bad = []
def check(what, ok): print(("ok    " if ok else "FAIL  ") + what); ok or bad.append(what)
try:
    srv = subprocess.Popen(SRV, cwd=ROOT, stderr=subprocess.DEVNULL)
    check("first write", req(b"POST", b"/users", b"first")[0] == 201)
    big, acked, st = b"x" * (512 * 1024), 1, 201
    while st == 201 and acked < 2000:
        st = req(b"POST", b"/users", big)[0]; acked += st == 201
    check("a write on a full disk answers 503 (after %d acknowledged)" % acked, st == 503)
    check("reads go on", req(b"GET", b"/users/1") == (200, b"first\n") and req(b"GET", b"/users")[0] == 200)
    check("the server keeps running", srv.poll() is None)
    subprocess.run(["mount", "-o", "remount,size=400m", W], check=True)
    st, b = req(b"POST", b"/users", b"after"); acked += st == 201
    check("writes resume once there is room", st == 201)
    srv.terminate(); srv.wait(); srv = subprocess.Popen(SRV, cwd=ROOT, stderr=subprocess.DEVNULL)
    st, b = req(b"GET", b"/users"); check("a restart recovers all %d acknowledged writes" % acked, st == 200 and int(b) == acked)
    srv.terminate(); srv.wait()
finally:
    subprocess.run(["umount", W])
sys.exit(1 if bad else 0)
