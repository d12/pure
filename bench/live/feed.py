# End to end on examples/app/feed.pure under pure serve: N users follow ada over HTTP, each opens a WebSocket to
# /cable with its bearer token and subscribes to its feed; ada posts P times; reports how long until every
# follower has every post.  python3 bench/live/feed.py PORT N P
import socket, sys, time, json, selectors, os
port, n, posts = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
def http(s, method, path, body=b"", hdr=""):
    s.sendall(f"{method} {path} HTTP/1.1\r\nhost: x\r\ncontent-length: {len(body)}\r\ncontent-type: application/x-www-form-urlencoded\r\n{hdr}\r\n".encode() + body)
    b = b""
    while b"\r\n\r\n" not in b: b += s.recv(65536)
    h, rest = b.split(b"\r\n\r\n", 1); cl = 0
    for line in h.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"): cl = int(line.split(b":")[1])
    while len(rest) < cl: rest += s.recv(65536)
    return int(h.split(b" ")[1]), rest[:cl]
def conn():
    s = socket.create_connection(("127.0.0.1", port)); s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1); return s
c = conn(); tag = os.urandom(3).hex()
def signup(name):
    st, b = http(c, "POST", "/signup", f"name={name}&email={name}%40x.y&password=hunter222".encode()); assert st == 201, (st, b); return json.loads(b)["token"]
t0 = time.time(); ada = signup("ada" + tag); toks = []
for i in range(n):
    t = signup(f"u{tag}_{i}"); toks.append(t); st, _ = http(c, "POST", f"/follow/ada{tag}", b"", f"authorization: Bearer {t}\r\n"); assert st == 204
print(f"{n} users signed up and following in {time.time() - t0:.1f} s")
def mask(p):
    k = os.urandom(4); return bytes([0x81, 0x80 | len(p)]) + k + bytes(b ^ k[i % 4] for i, b in enumerate(p))
sel = selectors.DefaultSelector(); socks = []
t0 = time.time()
for t in toks:
    s = conn(); s.sendall(f"GET /cable HTTP/1.1\r\nhost: x\r\nupgrade: websocket\r\nconnection: Upgrade\r\nsec-websocket-version: 13\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\nauthorization: Bearer {t}\r\n\r\n".encode()); socks.append(s)
for s in socks:
    b = b""
    while b"welcome" not in b: b += s.recv(4096)
    assert b.startswith(b"HTTP/1.1 101"), b[:80]
    s.sendall(mask(b'{"command":"subscribe","channel":"feed"}'))
for s in socks:
    b = b""
    while b"confirm" not in b: b += s.recv(4096)
    s.setblocking(False); sel.register(s, selectors.EVENT_READ, [b"", 0])
print(f"{n} WebSockets open and subscribed in {time.time() - t0:.1f} s")
lat = []
for p in range(posts):
    t0 = time.time(); st, _ = http(c, "POST", "/posts", f"post {p}".encode(), f"authorization: Bearer {ada}\r\n"); assert st == 201
    left = n
    while left:
        for key, _ in sel.select(5):
            d = key.data; d[0] += key.fileobj.recv(65536)
            while len(d[0]) >= 2:
                l, h = d[0][1] & 127, 2
                if l == 126: l, h = int.from_bytes(d[0][2:4], "big"), 4
                if len(d[0]) < h + l: break
                m = json.loads(d[0][h:h + l]); d[0] = d[0][h + l:]
                if m.get("channel") == "feed" and m["message"]["body"] == f"post {p}": left -= 1
    lat.append(time.time() - t0)
lat.sort(); print(f"post to {n} followers' sockets: p50 {lat[len(lat)//2]*1e3:.1f} ms, max {lat[-1]*1e3:.1f} ms over {posts} posts (including the post's durable commit)")
