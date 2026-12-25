#!/bin/sh
# examples/receipts.pure live, against HTTPS stand-ins for S3, Gmail and Google OAuth (tests/fakes.py): TLS to a
# private CA, SigV4 checked by botocore, OAuth refresh, keep-alive, chunked bodies, faults.  Run from the repo root;
# OAUTH=oauth2-basic sends the client in a Basic header.
set -e
D=$(mktemp -d); P=${PORT:-19480}; F=$((P+1))
trap 'kill $(cat $D/pids 2>/dev/null) 2>/dev/null; rm -rf $D' EXIT
openssl req -x509 -new -nodes -newkey rsa:2048 -keyout $D/ca.key -out $D/ca.pem -days 2 -subj "/CN=stand-in root" -addext basicConstraints=critical,CA:TRUE >/dev/null 2>&1
openssl req -new -nodes -newkey ec -pkeyopt ec_paramgen_curve:P-256 -keyout $D/srv.key -out $D/srv.csr -subj "/CN=localhost" >/dev/null 2>&1
printf "subjectAltName=DNS:localhost\n" > $D/ext
openssl x509 -req -in $D/srv.csr -CA $D/ca.pem -CAkey $D/ca.key -CAcreateserial -out $D/srv.pem -days 2 -extfile $D/ext >/dev/null 2>&1
python3 tests/fakes.py $F $D/srv.pem $D/srv.key $((P+2)) 2>$D/fakes.log & echo $! >> $D/pids
AWS_ACCESS_KEY_ID=AKIDPURETEST AWS_SECRET_ACCESS_KEY=pure-test-secret-key OAUTH_CLIENT_ID=pure-client OAUTH_CLIENT_SECRET=pure-client-secret OAUTH_USER_AGENT=pure-test/1.0 OAUTH_REFRESH_TOKEN=another-account OAUTH_REFRESH_TOKEN_GMAIL=pure-refresh-token \
  build/pure serve lib/bytes.pure lib/codec.pure lib/s3.pure lib/gmail.pure framework/http.pure examples/receipts.pure main --frame http.framer --trap http.trap --port $P --ca $D/ca.pem --violations $D/violations \
  --endpoint s3=https://localhost:$F --sign s3=aws4:us-east-1:s3 \
  --endpoint gmail=https://localhost:$F --sign gmail=${OAUTH:-oauth2}:https://localhost:$F/token 2>$D/serve.log & echo $! >> $D/pids
sleep 1.5; fail=0
check() { # WANT-STATUS WANT-BODY-SUBSTRING CURL-ARGS...
  want=$1; sub=$2; shift 2; out=$(curl -s -w '\n%{http_code}' "$@" 2>&1); code=$(echo "$out" | tail -1); body=$(echo "$out" | sed '$d')
  if [ "$code" = "$want" ] && echo "$body" | grep -q -- "$sub"; then echo "ok   $code $* -> $(echo "$body" | head -1)"; else echo "FAIL $* -> $code $body (wanted $want '$sub')"; fail=1; fi
}
U=http://localhost:$P
check 201 "stored r1" -X PUT --data "total 12.50" $U/receipts/r1
check 200 "total 12.50" $U/receipts/r1
check 409 "already exists" -X PUT --data "again" $U/receipts/r1
check 201 "stored throttle-1" -X PUT --data "x" $U/receipts/throttle-1
check 502 "outside its contract" $U/receipts/teapot-1
check 502 "unreachable" $U/receipts/reset-1
check 404 "no such receipt" $U/receipts/nothere
check 200 "18c" $U/inbox/r1
check 204 "" -X DELETE $U/receipts/r1
check 404 "no such receipt" $U/receipts/r1
check 404 "no route" "$U/receipts/a%20b"
curl -s https://localhost:$F/gmail/v1/fake/expire-token --cacert $D/ca.pem >/dev/null
check 202 "authorisation revoked" -X PUT --data "y" $U/receipts/r2
# backups to S3: a database, a full and two incrementals, shipped (twice: the second uploads nothing), fetched, restored
python3 -c "
import struct,sys
def e(b): return struct.pack('<Q',len(b))+b+b'\\0'*((-len(b))%8)
sys.stdout.buffer.write(b''.join(e(b'k%05d'%i)+e(b'v%d'%i) for i in range(5000)))" > $D/entries
build/pure backup import $D/entries -o $D/db >/dev/null
build/pure backup export $D/db -d $D/bk >/dev/null && build/pure backup export $D/db -d $D/bk >/dev/null 2>&1 || true
export AWS_ACCESS_KEY_ID=AKIDPURETEST AWS_SECRET_ACCESS_KEY=pure-test-secret-key AWS_REGION=us-east-1
B=https://localhost:$F/backups/node-1
out=$(build/pure backup ship $D/bk $B --ca $D/ca.pem); echo "$out" | grep -q "shipped" && echo "ok   $out" || { echo "FAIL ship: $out"; fail=1; }
out=$(build/pure backup ship $D/bk $B --ca $D/ca.pem); echo "$out" | grep -q "shipped 0 of" && echo "ok   again: $out" || { echo "FAIL reship: $out"; fail=1; }
out=$(build/pure backup fetch $B $D/got --ca $D/ca.pem); echo "$out" | grep -q "fetched" && echo "ok   $out" || { echo "FAIL fetch: $out"; fail=1; }
mkdir $D/many; f=$(ls $D/bk | head -1); for s in 7 8 9; do cp $D/bk/$f $D/many/0000000000000000000$s.full.pbk; done  # three files: the stand-in lists two a page
build/pure backup ship $D/many $B-many --ca $D/ca.pem >/dev/null; out=$(build/pure backup fetch $B-many $D/got-many --all --ca $D/ca.pem)
echo "$out" | grep -q "fetched 3 of 3" && echo "ok   paged listing: $out" || { echo "FAIL paged listing: $out"; fail=1; }
out=$(build/pure backup fetch $B-many $D/got-last --ca $D/ca.pem); [ "$(ls $D/got-last)" = 00000000000000000009.full.pbk ] && echo "ok   only the newest chain: $out" || { echo "FAIL newest chain: $out"; fail=1; }
out=$(build/pure backup fetch $B-many $D/got-8 --to 8 --ca $D/ca.pem); [ "$(ls $D/got-8)" = 00000000000000000008.full.pbk ] && echo "ok   the chain up to a commit" || { echo "FAIL chain to a commit: $out"; fail=1; }
export PURE_S3_PART=30000; build/pure backup ship $D/bk $B-parts --ca $D/ca.pem >/dev/null; out=$(build/pure backup fetch $B-parts $D/got-parts --ca $D/ca.pem); unset PURE_S3_PART
cmp -s "$D/bk/$f" "$D/got-parts/$f" && echo "ok   in parts, up and down: $out" || { echo "FAIL parts: $out"; fail=1; }
out=$(env -u AWS_ACCESS_KEY_ID -u AWS_SECRET_ACCESS_KEY PURE_IMDS=127.0.0.1:$((P+2)) build/pure backup ship $D/bk $B-role --ca $D/ca.pem 2>&1)
echo "$out" | grep -q "shipped 1 of 1" && echo "ok   instance-role keys (IMDSv2): $out" || { echo "FAIL instance role: $out"; fail=1; }
if cmp -s "$D/bk/$(ls $D/bk | head -1)" "$D/got/$(ls $D/got | head -1)" && build/pure backup restore -d $D/got -o $D/db2 >/dev/null; then echo "ok   restored from the fetched copy"; else echo "FAIL restore from fetched copy"; fail=1; fi
grep -q "nonconforming" $D/violations && echo "ok   violation log: $(tail -1 $D/violations)" || { echo "FAIL no violation logged"; fail=1; }
if grep -q "signature mismatch" $D/fakes.log; then echo "FAIL a SigV4 signature did not verify"; cat $D/fakes.log; fail=1; fi
exit $fail
