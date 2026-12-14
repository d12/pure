#!/bin/sh
# TLS 1.3 interop: build/tls-check (src/tls.c) against OpenSSL servers (python3's ssl module) with RSA, RSA-4096
# and ECDSA chains, plus the failures that must be refused (wrong host, untrusted root, expired).  Run from the repo root.
set -e
D=$(mktemp -d); trap 'kill $(cat $D/pids 2>/dev/null) 2>/dev/null; rm -rf $D' EXIT
# OpenSSL 3 makes the certificates (an expired one needs -days -1, EC keys -pkeyopt): macOS's /usr/bin/openssl is
# LibreSSL, which refuses both, so Homebrew's openssl@3 is used when it is there.  $OPENSSL overrides.
if [ -z "$OPENSSL" ]; then OPENSSL=openssl
  for o in /opt/homebrew/opt/openssl@3/bin/openssl /usr/local/opt/openssl@3/bin/openssl; do [ -x $o ] && OPENSSL=$o && break; done; fi
$OPENSSL version | grep -q '^OpenSSL [3-9]' || { echo "tls-interop: needs OpenSSL 3 to make test certificates (got: $($OPENSSL version)); brew install openssl@3 or set OPENSSL=" >&2; exit 1; }
run() { if ! "$@" >$D/log 2>&1; then echo "tls-interop: failed: $*" >&2; cat $D/log >&2; exit 1; fi; }
mk() { # NAME CAKEYOPT LEAFKEYOPT DAYS SAN
  run $OPENSSL req -x509 -new -nodes $2 -keyout $D/$1-ca.key -out $D/$1-ca.pem -days 30 -subj "/CN=$1 test root" -addext basicConstraints=critical,CA:TRUE
  run $OPENSSL req -new -nodes $3 -keyout $D/$1.key -out $D/$1.csr -subj "/CN=$1 leaf"
  printf "subjectAltName=$5\nbasicConstraints=CA:FALSE\n" > $D/$1.ext
  run $OPENSSL x509 -req -in $D/$1.csr -CA $D/$1-ca.pem -CAkey $D/$1-ca.key -CAcreateserial -out $D/$1.pem -days $4 -extfile $D/$1.ext
}
mk rsa "-newkey rsa:2048" "-newkey rsa:2048" 10 "DNS:localhost,IP:127.0.0.1"
mk rsa4k "-newkey rsa:4096" "-newkey rsa:4096" 10 "DNS:*.example.test,DNS:localhost"
mk ec "-newkey ec -pkeyopt ec_paramgen_curve:P-384" "-newkey ec -pkeyopt ec_paramgen_curve:P-256" 10 "DNS:localhost"
mk ec384 "-newkey ec -pkeyopt ec_paramgen_curve:P-256" "-newkey ec -pkeyopt ec_paramgen_curve:P-384" 10 "DNS:localhost"
mk old "-newkey rsa:2048" "-newkey rsa:2048" -1 "DNS:localhost"
cat > $D/srv.py <<'PY'
import ssl, sys, socket, threading
port, cert, key = int(sys.argv[1]), sys.argv[2], sys.argv[3]
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.minimum_version = ssl.TLSVersion.TLSv1_3; ctx.load_cert_chain(cert, key)
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", port)); s.listen(16)
def serve(c):
    try:
        t = ctx.wrap_socket(c, server_side=True); d = b""
        while b"\r\n\r\n" not in d: d += t.recv(4096)
        body = b"hello over TLS 1.3, " + t.cipher()[0].encode() + b"\n" + b"x" * 40000
        t.sendall(b"HTTP/1.1 200 OK\r\ncontent-length: %d\r\nconnection: close\r\n\r\n" % len(body) + body); t.unwrap()
    except Exception as e: pass
    finally: c.close()
while True:
    c, _ = s.accept(); threading.Thread(target=serve, args=(c,), daemon=True).start()
PY
p=19440; for n in rsa rsa4k ec ec384 old; do p=$((p+1)); python3 $D/srv.py $p $D/$n.pem $D/$n.key & echo $! >> $D/pids; done; sleep 1
fail=0
expect() { # WANT PORT CA NAME
  out=$(build/tls-check 127.0.0.1 $2 $3 $4 2>&1 || true)
  if echo "$out" | grep -q "$1"; then echo "ok   $2 $4: $(echo "$out" | head -1)"; else echo "FAIL $2 $4 (wanted '$1'): $out" | head -3; fail=1; fi
}
expect "hello over TLS 1.3" 19441 $D/rsa-ca.pem localhost
expect "hello over TLS 1.3" 19441 $D/rsa-ca.pem 127.0.0.1
expect "hello over TLS 1.3" 19442 $D/rsa4k-ca.pem api.example.test
expect "hello over TLS 1.3" 19443 $D/ec-ca.pem localhost
expect "hello over TLS 1.3" 19444 $D/ec384-ca.pem localhost
expect "does not name the host" 19441 $D/rsa-ca.pem otherhost
expect "does not name the host" 19442 $D/rsa4k-ca.pem a.b.example.test
expect "not signed by a trusted root" 19441 $D/ec-ca.pem localhost
expect "expired" 19445 $D/old-ca.pem localhost
exit $fail
