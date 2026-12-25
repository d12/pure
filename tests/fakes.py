# Local HTTPS stand-ins for S3, the Gmail API and Google's OAuth token endpoint, for testing `pure serve`
# contracts without accounts or credentials (tests/services.sh).  The S3 stand-in checks every request's
# SigV4 signature with botocore (an independent implementation) and the payload hash, as S3 does.
#   python3 tests/fakes.py PORT CERT KEY
# Faults by object key: slow-* answers after 2 s, throttle-* answers 503 SlowDown on the first try,
# teapot-* answers 418, reset-* closes the connection without answering.  Gmail: a recipient containing
# "ratelimit" gets 429, "bounce" gets 400; the token from /token is required and expires on request.
import base64, hashlib, json, re, ssl, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from botocore.auth import S3SigV4Auth
from botocore.awsrequest import AWSRequest
from botocore.credentials import Credentials

AKID, SECRET, REGION = "AKIDPURETEST", "pure-test-secret-key", "us-east-1"
CLIENT_ID, CLIENT_SECRET, REFRESH = "pure-client", "pure-client-secret", "pure-refresh-token"
objects, parts, seen, mail, lock = {}, {}, set(), [], threading.Lock()
state = {"token": None, "tokens_issued": 0}

class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def send(self, status, body=b"", headers=(), chunked=False):
        self.send_response(status)
        for k, v in headers: self.send_header(k, v)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked"); self.end_headers()
            for i in range(0, len(body), 7): self.wfile.write(b"%x\r\n%s\r\n" % (len(body[i:i + 7]), body[i:i + 7]))
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def s3err(self, status, code):
        self.send(status, b'<?xml version="1.0" encoding="UTF-8"?>\n<Error><Code>%s</Code><Message>%s</Message><RequestId>1</RequestId></Error>' % (code.encode(), code.encode()), [("Content-Type", "application/xml")])
    def body(self):
        n = int(self.headers.get("Content-Length") or 0); return self.rfile.read(n) if n else b""
    def handle_any(self):
        b = self.body(); u = urllib.parse.urlsplit(self.path)
        if u.path == "/token": return self.token(b)
        if u.path.startswith("/gmail/v1/"): return self.gmail(u, b)
        return self.s3(u, b)
    do_GET = do_PUT = do_POST = do_DELETE = do_HEAD = handle_any
    # ---- S3
    def s3(self, u, b):
        auth = self.headers.get("Authorization", "")
        if not auth.startswith("AWS4-HMAC-SHA256 "): return self.s3err(403, "AccessDenied")
        f = dict(p.strip().split("=", 1) for p in auth[17:].split(","))
        akid, date, region, service, _ = f["Credential"].split("/")
        if akid != AKID: return self.s3err(403, "InvalidAccessKeyId")
        tok = self.headers.get("x-amz-security-token")
        if tok is not None and (tok != ROLE_TOKEN or "x-amz-security-token" not in f["SignedHeaders"]): return self.s3err(403, "InvalidToken")
        if region != REGION: return self.s3err(400, "AuthorizationHeaderMalformed")
        if self.headers.get("x-amz-content-sha256") != hashlib.sha256(b).hexdigest(): return self.s3err(400, "XAmzContentSHA256Mismatch")
        signed = f["SignedHeaders"].split(";")
        if "host" not in signed or "x-amz-date" not in signed: return self.s3err(403, "AccessDenied")
        rq = AWSRequest(method=self.command, url="https://" + self.headers["Host"] + self.path, data=b, headers={h: self.headers[h] for h in signed})
        a = S3SigV4Auth(Credentials(AKID, SECRET), "s3", REGION); rq.context["timestamp"] = self.headers["x-amz-date"]
        sig = a.signature(a.string_to_sign(rq, a.canonical_request(rq)), rq)
        if sig != f["Signature"]:
            sys.stderr.write("fakes: signature mismatch\n" + a.canonical_request(rq) + "\n"); return self.s3err(403, "SignatureDoesNotMatch")
        key = urllib.parse.unquote(u.path[1:]); base = key.rsplit("/", 1)[-1]
        if base.startswith("reset-"): self.close_connection = True; self.connection.shutdown(2); return
        if base.startswith("slow-"): time.sleep(2)
        if base.startswith("teapot-"): return self.send(418, b"I'm a teapot")
        if base.startswith("throttle-") and (self.command, key) not in seen:
            seen.add((self.command, key)); return self.s3err(503, "SlowDown")
        if key == "" and self.command == "GET" and "list-type=2" in u.query:  # ListObjectsV2, two keys a page
            q = dict(urllib.parse.parse_qsl(u.query)); pre = q.get("prefix", ""); ks = sorted(k for k in objects if k.startswith(pre) and k > q.get("start-after", ""))
            start = int(q.get("continuation-token", "0")); page = ks[start:start + 2]; more = start + 2 < len(ks)
            body = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<ListBucketResult><Name>b</Name><Prefix>%s</Prefix><KeyCount>%d</KeyCount><IsTruncated>%s</IsTruncated>%s%s</ListBucketResult>" % (
                pre, len(page), "true" if more else "false", "<NextContinuationToken>%d</NextContinuationToken>" % (start + 2) if more else "",
                "".join("<Contents><Key>%s</Key><Size>%d</Size></Contents>" % (k, len(objects[k])) for k in page))
            return self.send(200, body.encode(), [("Content-Type", "application/xml")])
        cs = self.headers.get("x-amz-checksum-sha256")
        if cs and cs != base64.b64encode(hashlib.sha256(b).digest()).decode(): return self.s3err(400, "BadDigest")
        q = dict(urllib.parse.parse_qsl(u.query, keep_blank_values=True))
        if self.command == "POST" and "uploads" in q:  # multipart: S3 asks 5 MB of every part but the last; here any size
            i = "up/%d+=" % len(parts); parts[i] = {}; return self.send(200, ("<InitiateMultipartUploadResult><UploadId>%s</UploadId></InitiateMultipartUploadResult>" % i).encode())
        if "uploadId" in q and q["uploadId"] not in parts: return self.s3err(404, "NoSuchUpload")
        if self.command == "PUT" and "partNumber" in q:
            if not cs: return self.s3err(400, "InvalidRequest")
            parts[q["uploadId"]][int(q["partNumber"])] = b; return self.send(200, b"", [("ETag", '"%s"' % hashlib.md5(b).hexdigest()), ("x-amz-checksum-sha256", cs)])
        if self.command == "POST" and "uploadId" in q:
            got = re.findall(r'<Part><ChecksumSHA256>([^<]+)</ChecksumSHA256><ETag>"(\w+)"</ETag><PartNumber>(\d+)</PartNumber></Part>', b.decode()); ps = parts.pop(q["uploadId"])
            if [(base64.b64encode(hashlib.sha256(ps[k]).digest()).decode(), hashlib.md5(ps[k]).hexdigest(), str(k)) for k in sorted(ps)] != got: return self.send(200, b"<Error><Code>InvalidPart</Code></Error>")
            objects[key] = b"".join(ps[k] for k in sorted(ps)); return self.send(200, b"<CompleteMultipartUploadResult><Key>x</Key></CompleteMultipartUploadResult>")
        if self.command == "PUT":
            with lock:
                if self.headers.get("If-None-Match") == "*" and key in objects: return self.s3err(412, "PreconditionFailed")
                objects[key] = b
            return self.send(200, b"", [("ETag", '"%s"' % hashlib.md5(b).hexdigest())])
        if self.command in ("GET", "HEAD"):
            if key not in objects: return self.s3err(404, "NoSuchKey")
            m = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range") or "")
            if m: return self.send(206, objects[key][int(m[1]):int(m[2]) + 1], [("Content-Range", "bytes %s-%s/%d" % (m[1], m[2], len(objects[key])))])
            return self.send(200, objects[key] if self.command == "GET" else b"", [("ETag", '"%s"' % hashlib.md5(objects[key]).hexdigest()), ("Content-Type", "application/octet-stream")], chunked=self.command == "GET")
        if self.command == "DELETE":
            with lock: objects.pop(key, None)
            return self.send(204)
        return self.s3err(405, "MethodNotAllowed")
    # ---- Google OAuth and Gmail
    def token(self, b):
        p = dict(urllib.parse.parse_qsl(b.decode()))
        basic = self.headers.get("Authorization", "")  # oauth2-basic: the client in a Basic header and not in the form, with a user agent, as Reddit wants it
        if basic.startswith("Basic ") and "client_id" not in p and self.headers.get("User-Agent") == "pure-test/1.0":
            p["client_id"], _, p["client_secret"] = base64.b64decode(basic[6:]).decode().partition(":")
        if p.get("grant_type") != "refresh_token" or p.get("client_id") != CLIENT_ID or p.get("client_secret") != CLIENT_SECRET or p.get("refresh_token") != REFRESH:
            return self.send(400, b'{"error": "invalid_grant"}', [("Content-Type", "application/json")])
        state["tokens_issued"] += 1; state["token"] = "ya29.test-%d" % state["tokens_issued"]
        return self.send(200, json.dumps({"access_token": state["token"], "expires_in": 3599, "token_type": "Bearer"}, indent=2).encode(), [("Content-Type", "application/json")])
    def gerr(self, code, reason, msg):
        self.send(code, json.dumps({"error": {"code": code, "message": msg, "errors": [{"message": msg, "domain": "global", "reason": reason}]}}, indent=2).encode(), [("Content-Type", "application/json; charset=UTF-8")])
    def gmail(self, u, b):
        if u.path == "/gmail/v1/fake/expire-token": state["token"] = "revoked"; return self.send(200, b"ok")
        if not state["token"] or self.headers.get("Authorization") != "Bearer " + state["token"]: return self.gerr(401, "authError", "Invalid Credentials")
        if u.path == "/gmail/v1/users/me/messages/send" and self.command == "POST":
            try: raw = base64.urlsafe_b64decode(json.loads(b)["raw"]).decode()
            except Exception as e: return self.gerr(400, "invalidArgument", "Invalid value for raw: %s" % e)
            hdr = raw.split("\r\n\r\n", 1)[0]
            to = [l[4:] for l in hdr.split("\r\n") if l.lower().startswith("to: ")]
            if not to: return self.gerr(400, "invalidArgument", "Recipient address required")
            if "ratelimit" in to[0]: return self.gerr(429, "rateLimitExceeded", "Rate Limit Exceeded")
            if "bounce" in to[0]: return self.gerr(400, "failedPrecondition", "Invalid To header")
            with lock: mail.append(raw); mid = "18c%013x" % len(mail)
            return self.send(200, json.dumps({"id": mid, "threadId": mid, "labelIds": ["SENT"]}, indent=2).encode(), [("Content-Type", "application/json; charset=UTF-8")])
        if u.path == "/gmail/v1/users/me/messages" and self.command == "GET":
            q = dict(urllib.parse.parse_qsl(u.query)); n = int(q.get("maxResults", "100"))
            ids = ["18c%013x" % (i + 1) for i, m in enumerate(mail) if q.get("q", "") in m][::-1][:n]
            out = {"messages": [{"id": i, "threadId": i} for i in ids], "resultSizeEstimate": len(ids)} if ids else {"resultSizeEstimate": 0}
            return self.send(200, json.dumps(out, indent=2).encode(), [("Content-Type", "application/json; charset=UTF-8")], chunked=True)
        return self.gerr(404, "notFound", "Not Found")

class Imds(BaseHTTPRequestHandler):  # EC2 instance metadata (IMDSv2): the instance role's temporary keys
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def reply(self, code, body):
        self.send_response(code); self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def do_PUT(self):
        ok = self.path == "/latest/api/token" and self.headers.get("x-aws-ec2-metadata-token-ttl-seconds")
        self.reply(200 if ok else 400, b"imds-session-token" if ok else b"")
    def do_GET(self):
        if self.headers.get("x-aws-ec2-metadata-token") != "imds-session-token": return self.reply(401, b"")
        if self.path == "/latest/meta-data/iam/security-credentials/": return self.reply(200, b"pure-node")
        if self.path == "/latest/meta-data/iam/security-credentials/pure-node":
            exp = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(time.time() + 6 * 3600))
            return self.reply(200, json.dumps({"Code": "Success", "Type": "AWS-HMAC", "AccessKeyId": AKID, "SecretAccessKey": SECRET, "Token": ROLE_TOKEN, "Expiration": exp}, indent=2).encode())
        self.reply(404, b"")
ROLE_TOKEN = "role-session-token"

port, cert, key = int(sys.argv[1]), sys.argv[2], sys.argv[3]
if len(sys.argv) > 4: threading.Thread(target=ThreadingHTTPServer(("127.0.0.1", int(sys.argv[4])), Imds).serve_forever, daemon=True).start()
srv = ThreadingHTTPServer(("127.0.0.1", port), H); srv.daemon_threads = True
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(cert, key); srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
srv.serve_forever()
