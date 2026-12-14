# Save-to-live latency of pure serve --reload (docs/reload.md).  Start the server with --reload first, then:
#   python3 bench/reload.py PORT PATH FILE OLD
# FILE is one of the served files, OLD a string literal in it (with its quotes) that the answer at PATH contains;
# each round replaces it (write a temp file, rename it over FILE, as editors do) and measures
#   latest: save, then one request with "pure-want-version: latest", until its response arrives
#   poll:   save, then plain requests until the new text appears (the --reload-ms poll)
#   base:   one plain request, no edit
import socket, time, statistics, os, sys
port, path, fn, old = int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4]
def req(hdr=""):
    s = socket.create_connection(("127.0.0.1", port)); s.sendall(f"GET {path} HTTP/1.1\r\nhost: localhost\r\n{hdr}connection: close\r\n\r\n".encode())
    b = b""
    while True:
        d = s.recv(65536)
        if not d: break
        b += d
    s.close(); return b.decode(errors="replace")
src = open(fn).read(); assert old in src, "OLD is not in FILE"
def save(w): open(fn + ".tmp", "w").write(src.replace(old, '"' + w + '"')); os.replace(fn + ".tmp", fn)
res = {"latest": [], "poll": [], "base": []}
try:
    for i in range(30):
        w = f"{old.strip(chr(34))} L{i}"; t0 = time.perf_counter(); save(w); r = req("pure-want-version: latest\r\n"); res["latest"].append((time.perf_counter() - t0) * 1e3); assert w in r, r
        w = f"{old.strip(chr(34))} P{i}"; t0 = time.perf_counter(); save(w)
        while w not in req(): pass
        res["poll"].append((time.perf_counter() - t0) * 1e3)
        t0 = time.perf_counter(); req(); res["base"].append((time.perf_counter() - t0) * 1e3)
finally:
    open(fn, "w").write(src)
for k, v in res.items(): v.sort(); print(f"{k:8s} median {statistics.median(v):7.3f} ms  p90 {v[int(len(v) * 0.9)]:7.3f}  max {v[-1]:7.3f}")
