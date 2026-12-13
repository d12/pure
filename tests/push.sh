#!/bin/sh
# examples/notify.pure live: webhooks, Web Push and FCM through `pure serve --tick` against HTTPS stand-ins (tests/push-fakes.py)
# that verify every HMAC, VAPID JWT and RS256 assertion and decrypt every push with an independent implementation; and the
# address policy refusing private, link-local and unresolvable hosts.  Needs python3 with the cryptography package.  Run from
# the repo root.
set -e
D=$(mktemp -d); P=${PORT:-19580}; F=$((P+1))
trap 'kill $(cat $D/pids 2>/dev/null) 2>/dev/null; rm -rf $D' EXIT
openssl req -x509 -new -nodes -newkey rsa:2048 -keyout $D/ca.key -out $D/ca.pem -days 2 -subj "/CN=stand-in root" -addext basicConstraints=critical,CA:TRUE >/dev/null 2>&1
openssl req -new -nodes -newkey ec -pkeyopt ec_paramgen_curve:P-256 -keyout $D/srv.key -out $D/srv.csr -subj "/CN=localhost" >/dev/null 2>&1
printf "subjectAltName=DNS:localhost\n" > $D/ext
openssl x509 -req -in $D/srv.csr -CA $D/ca.pem -CAkey $D/ca.key -CAcreateserial -out $D/srv.pem -days 2 -extfile $D/ext >/dev/null 2>&1
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out $D/vapid.pem 2>/dev/null          # the app's VAPID key (PKCS#8)
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out $D/recv.pem 2>/dev/null           # the browser's subscription key
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out $D/sa.pem 2>/dev/null               # the service account's key
openssl pkey -in $D/sa.pem -pubout -out $D/sa.pub 2>/dev/null
python3 -I - "$D" "$F" <<'EOF'
import base64, json, os, sys
from cryptography.hazmat.primitives import serialization
d, port = sys.argv[1], sys.argv[2]
k = serialization.load_pem_private_key(open(d + "/recv.pem", "rb").read(), None)
pub = k.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
b64 = lambda b: base64.urlsafe_b64encode(b).rstrip(b"=").decode()
auth = os.urandom(16); open(d + "/recv.pem.auth", "w").write(b64(auth))
for name in ("s1", "gone"):
    open(d + "/sub-" + name, "w").write(json.dumps({"endpoint": "https://localhost:%s/push/%s" % (port, name), "keys": {"p256dh": b64(pub), "auth": b64(auth)}}))
json.dump({"type": "service_account", "project_id": "pure-demo", "client_email": "pure-test@pure-demo.iam.gserviceaccount.com",
           "private_key": open(d + "/sa.pem").read(), "token_uri": "https://localhost:%s/token" % port}, open(d + "/sa.json", "w"))
EOF
python3 tests/push-fakes.py $F $D/srv.pem $D/srv.key $D/recv.pem $D/sa.pub 2>$D/fakes.log & echo $! >> $D/pids
L="lib/bytes.pure lib/table.pure lib/codec.pure lib/json.pure lib/jobs.pure lib/webhooks.pure lib/webpush.pure lib/fcm.pure framework/http.pure"
build/pure serve $L examples/notify.pure main --frame http.framer --trap http.trap --port $P --db $D/db --tick work --ca $D/ca.pem \
  --endpoint webhooks=public --endpoint webpush=public --allow-net 127.0.0.0/8 --key vapid=$D/vapid.pem \
  --endpoint fcm=https://localhost:$F --sign fcm=gcp-sa:$D/sa.json:https://www.googleapis.com/auth/firebase.messaging 2>$D/serve.log & echo $! >> $D/pids
sleep 1.5; fail=0; U=http://localhost:$P
ok() { echo "ok   $*"; }; bad() { echo "FAIL $*"; fail=1; }
post() { curl -s -X POST --data-binary "$2" $U$1; }
SECRET=$(post /hooks "https://localhost:$F/hook/ok" | cut -d' ' -f2)
post /hooks "https://localhost:$F/hook/fail" >/dev/null
for u in https://10.1.2.3/x http://169.254.169.254/latest/meta-data https://nosuch.invalid/x https://10.0.0.1.nip.io/x "https://0x7f.1/x"; do post /hooks "$u" >/dev/null; done
post /webpush "$(cat $D/sub-s1)" >/dev/null; post /webpush "$(cat $D/sub-gone)" >/dev/null
post /fcm tok-1 >/dev/null; post /fcm dead-token >/dev/null
post /events "hello from pure" >/dev/null
for i in $(seq 1 40); do n=$(curl -s $U/deliveries | wc -l); [ "$n" -ge 12 ] && break; sleep 0.5; done  # 11 jobs, one retried once
curl -s $U/deliveries > $D/del; cat $D/del | sed 's/^/     /'
c() { grep -c -- "$1" $D/del || true; }
[ "$(c ' delivered$')" -ge 3 ] && ok "deliveries: hook, retried hook and push delivered" || bad "delivered count"
[ "$(c 'Refused')" = 5 ] && ok "5 hooks refused by the address policy (10/8, 169.254/16, NXDOMAIN, DNS to 240/4, malformed)" || bad "refusals: $(c Refused)"
[ "$(c 'gone: subscription removed')" = 1 ] && ok "410 removed the push subscription" || bad "push gone"
[ "$(c 'sent projects/pure-demo')" = 1 ] && ok "FCM accepted the message through a service-account token" || bad "fcm sent"
[ "$(c 'gone: token removed')" = 1 ] && ok "FCM UNREGISTERED removed the token" || bad "fcm gone"
curl -s https://localhost:$F/log --cacert $D/ca.pem > $D/log
python3 -I - "$D/log" "$SECRET" <<'EOF' || fail=1
import hmac, hashlib, json, sys
log, secret = json.load(open(sys.argv[1])), sys.argv[2]
bad = [e for e in log if e["kind"] == "error"]
if bad: print("FAIL stand-in rejected requests:", bad); sys.exit(1)
hooks = [e for e in log if e["kind"] == "hook" and e["path"] == "/hook/ok"]
t, v1 = [x.split("=", 1)[1] for x in hooks[0]["sig"].split(",")]
want = hmac.new(secret.encode(), (t + "." + hooks[0]["body"]).encode(), hashlib.sha256).hexdigest()
print(("ok  " if hmac.compare_digest(v1, want) else "FAIL") + " webhook signature verified with Python's hmac: t=%s, body %s" % (t, hooks[0]["body"]))
push = [e for e in log if e["kind"] == "push" and e.get("text")]
print(("ok  " if push and push[0]["text"] == "hello from pure" else "FAIL") + " push decrypted by cryptography (RFC 8291), VAPID ES256 verified: %r ttl=%s urgency=%s" % (push[0]["text"] if push else None, push[0]["ttl"] if push else "", push[0]["urgency"] if push else ""))
fails = [e for e in log if e["kind"] == "hook" and e["path"] == "/hook/fail"]
print(("ok  " if len(fails) == 2 else "FAIL") + " /hook/fail answered 500 once, and the job delivered it again (%d attempts)" % len(fails))
fcm = [e for e in log if e["kind"] == "fcm"]; tok = [e for e in log if e["kind"] == "token"]
print(("ok  " if fcm and len(tok) == 1 and all("error" not in e for e in fcm) else "FAIL") + " RS256 assertion verified, one token exchanged for %d FCM calls" % len(fcm))
if not (hmac.compare_digest(v1, want) and push and fcm and len(tok) == 1 and len(fails) == 2): sys.exit(1)
EOF
grep -q "pure serve" $D/serve.log && { echo "serve log:"; cat $D/serve.log; }
exit $fail
