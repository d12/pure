# Boot time: exec a server, then connect and send GET PATH every 1 ms until a complete 200 arrives; prints ms.
#   python3 bench/vsruby/boot.py PORT PATH CMD...   (best and median of 5 runs; the server is killed after each)
import socket, subprocess, sys, time, statistics, os, signal
port, path, cmd = int(sys.argv[1]), sys.argv[2], sys.argv[3:]
def get():
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=5)
        s.sendall(f"GET {path} HTTP/1.1\r\nhost: localhost\r\nconnection: close\r\n\r\n".encode()); b = b""
        while True:
            d = s.recv(65536)
            if not d: break
            b += d
        s.close(); return b.startswith(b"HTTP/1.1 200")
    except OSError: return False
ts = []
for _ in range(5):
    t0 = time.perf_counter(); p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    while not get(): time.sleep(0.001)
    ts.append((time.perf_counter() - t0) * 1e3); os.killpg(p.pid, signal.SIGKILL); p.wait(); time.sleep(0.3)
print(f"boot to first 200: best {min(ts):.1f} ms, median {statistics.median(ts):.1f} ms")
