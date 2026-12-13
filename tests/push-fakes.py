# HTTPS stand-ins for webhook receivers, a Web Push service, Google's token endpoint and FCM, for tests/push.sh.
# Each checks what the real one would, with an independent implementation (Python's hmac, the cryptography package):
#   /hook/*      records the delivery; tests/push.sh checks its t=,v1= HMAC with the secret the app issued.  /hook/fail
#                answers 500 to the first delivery, then 200.
#   /push/*      checks the VAPID JWT (ES256 under the k= key, aud = this origin, exp ahead) and decrypts the RFC 8291
#                body with the subscription's private key; /push/gone answers 410.
#   /token       RFC 7523 jwt-bearer: checks the RS256 assertion against the service account's public key, its iss,
#                aud and scope, and issues an access token.
#   /v1/projects/P/messages:send   needs that token; the device token "dead-token" is 404 UNREGISTERED.
#   GET /log     everything received, as JSON.
#   python3 tests/push-fakes.py PORT CERT KEY RECEIVER-KEY.pem SA-PUBLIC.pem
import base64, json, ssl, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, padding
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

PORT = int(sys.argv[1]); ORIGIN = "https://localhost:%d" % PORT
RECV = serialization.load_pem_private_key(open(sys.argv[4], "rb").read(), None)
AUTH = base64.urlsafe_b64decode(open(sys.argv[4] + ".auth").read().strip() + "==")
SA = serialization.load_pem_public_key(open(sys.argv[5], "rb").read())
log, lock, state = [], threading.Lock(), {"fail": 0, "token": None}

def b64d(s): return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))
def hkdf(salt, ikm, info, n): return HKDF(hashes.SHA256(), n, salt, info).derive(ikm)
def decrypt(body):
    salt, rs, idlen = body[:16], int.from_bytes(body[16:20], "big"), body[20]
    as_pub = body[21:21 + idlen]; ct = body[21 + idlen:]
    ua_pub = RECV.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    z = RECV.exchange(ec.ECDH(), ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), as_pub))
    ikm = hkdf(AUTH, z, b"WebPush: info\x00" + ua_pub + as_pub, 32)
    pt = AESGCM(hkdf(salt, ikm, b"Content-Encoding: aes128gcm\x00", 16)).decrypt(hkdf(salt, ikm, b"Content-Encoding: nonce\x00", 12), ct, None)
    assert rs == 4096 and pt.endswith(b"\x02"), "bad record"
    return pt[:-1].decode()
def vapid(h):
    assert h.startswith("vapid t="), "no vapid scheme"
    t, k = h[8:].split(", k=")
    head, claims, sig = t.split(".")
    pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b64d(k))
    raw = b64d(sig); pub.verify(encode_dss_signature(int.from_bytes(raw[:32], "big"), int.from_bytes(raw[32:], "big")), (head + "." + claims).encode(), ec.ECDSA(hashes.SHA256()))
    c = json.loads(b64d(claims)); assert json.loads(b64d(head))["alg"] == "ES256"
    assert c["aud"] == ORIGIN, "aud %s" % c["aud"]; assert time.time() < c["exp"] <= time.time() + 86400, "exp"; assert c["sub"].startswith("mailto:")
    return k

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def send(self, status, body=b"", ctype="application/json"):
        self.send_response(status); self.send_header("Content-Type", ctype); self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def setup(self):
        super().setup(); self.connection.settimeout(10)
    def note(self, **kv):
        with lock: log.append(dict(path=self.path, **kv))
    def do_GET(self):
        if self.path == "/log":
            with lock: return self.send(200, json.dumps(log).encode())
        self.send(404)
    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0); b = self.rfile.read(n) if n else b""; p = urllib.parse.urlsplit(self.path).path
        try:
            if p.startswith("/hook/"):
                self.note(kind="hook", sig=self.headers.get("webhook-signature"), id=self.headers.get("webhook-id"), body=b.decode())
                if p == "/hook/fail":
                    with lock: state["fail"] += 1; first = state["fail"] == 1
                    if first: return self.send(500, b"{}")
                return self.send(200, b"{}")
            if p.startswith("/push/"):
                k = vapid(self.headers.get("Authorization", "")); assert self.headers.get("Content-Encoding") == "aes128gcm"
                if p == "/push/gone": self.note(kind="push", text=None); return self.send(410)
                self.note(kind="push", text=decrypt(b), ttl=self.headers.get("TTL"), urgency=self.headers.get("Urgency"), k=k); return self.send(201)
            if p == "/token":
                f = urllib.parse.parse_qs(b.decode()); assert f["grant_type"] == ["urn:ietf:params:oauth:grant-type:jwt-bearer"]
                head, claims, sig = f["assertion"][0].split(".")
                SA.verify(b64d(sig), (head + "." + claims).encode(), padding.PKCS1v15(), hashes.SHA256())
                c = json.loads(b64d(claims)); assert c["iss"] == "pure-test@pure-demo.iam.gserviceaccount.com" and c["aud"] == ORIGIN + "/token"
                assert "firebase.messaging" in c["scope"] and c["iat"] <= time.time() + 5 < c["exp"]
                with lock: state["token"] = "ya29.test-%d" % len(log)
                self.note(kind="token"); return self.send(200, json.dumps({"access_token": state["token"], "expires_in": 3599, "token_type": "Bearer"}).encode())
            if p.startswith("/v1/projects/") and p.endswith("/messages:send"):
                with lock: tok = state["token"]
                if not tok or self.headers.get("Authorization") != "Bearer " + tok: self.note(kind="fcm", error="auth"); return self.send(401, b'{"error":{"code":401,"status":"UNAUTHENTICATED"}}')
                m = json.loads(b)["message"]; self.note(kind="fcm", token=m["token"], body=m["notification"]["body"])
                if m["token"] == "dead-token": return self.send(404, b'{"error":{"code":404,"status":"NOT_FOUND","details":[{"errorCode":"UNREGISTERED"}]}}')
                return self.send(200, json.dumps({"name": "projects/pure-demo/messages/0:%d" % len(log)}).encode())
            self.send(404)
        except Exception as e:
            self.note(kind="error", error=repr(e)); self.send(400, json.dumps({"error": repr(e)}).encode())

srv = ThreadingHTTPServer(("127.0.0.1", PORT), H)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(sys.argv[2], sys.argv[3]); ctx.minimum_version = ssl.TLSVersion.TLSv1_3
srv.socket = ctx.wrap_socket(srv.socket, server_side=True, do_handshake_on_connect=False) # handshake in the handler's thread: a client that
# opens a connection and then makes a blocking call (a token refresh) must not stall the accept loop
srv.serve_forever()
