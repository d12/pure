#!/bin/sh
# examples/billing.pure live: Stripe Checkout, webhooks and events, and Postmark mail through `pure serve --tick` against
# stand-ins (tests/billing-fakes.py) that check credentials, the API version, form bodies and idempotency keys with
# Python's own parsers, and sign webhooks with Python's hmac.  Needs python3 only.  Run from the repo root.
set -e
D=$(mktemp -d); P=${PORT:-19680}; F=$((P+1))
trap 'kill $(cat $D/pids 2>/dev/null) 2>/dev/null; wait 2>/dev/null; [ -n "$KEEP" ] && cp -r $D /tmp/billing-last; rm -rf $D' EXIT; trap 'exit 1' INT TERM HUP PIPE
WHSEC=whsec_$(head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n'); printf %s "$WHSEC" > $D/whsec
head -c 64 /dev/urandom > $D/unsub
sed "s|^base-url = .*|base-url = http://localhost:$P|; s|^postmark-password = .*|postmark-password = a-long-webhook-password|" examples/billing.conf > $D/billing.conf
for p in $P $F; do curl -s -o /dev/null http://127.0.0.1:$p/ && { echo "port $p is busy: a server from another run?"; exit 1; }; done
python3 tests/billing-fakes.py $F http://localhost:$P "$WHSEC" 2>$D/fakes.log & echo $! >> $D/pids
L=$(head -1 examples/billing.pure | cut -d' ' -f3-)
STRIPE_SECRET_KEY=sk_test_pure POSTMARK_API_TOKEN=pm-test-token build/pure serve $L examples/billing.pure main --frame http.framer --trap http.trap --port $P \
  --db $D/db --tick work --config $D/billing.conf --endpoint stripe=127.0.0.1:$F --sign stripe=bearer:STRIPE_SECRET_KEY --key stripe-webhook=$D/whsec \
  --endpoint postmark=127.0.0.1:$F --sign postmark=header:X-Postmark-Server-Token:POSTMARK_API_TOKEN --key unsubscribe=$D/unsub 2>$D/serve.log & echo $! >> $D/pids
sleep 1.5; fail=0; U=http://localhost:$P
ok() { echo "ok   $*"; }; bad() { echo "FAIL $*"; fail=1; }
log() { curl -s http://127.0.0.1:$F/_log; }
q() { python3 -I -c "import json,sys; l=json.load(sys.stdin); print($1)"; }
ID=$(curl -s -X POST --data-binary "$(printf 'Boulderhaus\nada@example.com\nfr')" $U/gyms)
curl -s -X POST $U/gyms/$ID/checkout >/dev/null
for i in $(seq 1 80); do URL=$(curl -s $U/gyms/$ID | sed -n 's/^checkout //p'); [ -n "$URL" ] && break; sleep 0.25; done
[ "$URL" = "https://checkout.stripe.test/c/pay/cs_test_1" ] && ok "checkout session created: $URL" || bad "checkout url: '$URL', jobs: $(curl -s $U/jobs | tr "\\n" " "), stand-in saw: $(log | q "l[\"requests\"]")"
[ "$(log | q 'l["made"], l["checkout_calls"]')" = "1 2" ] && ok "Stripe answered 500 after making it; the retry with the same idempotency key got the same session (1 made, 2 calls)" || bad "sessions: $(log | q 'l["made"], l["checkout_calls"], l["errors"]')"
curl -s -X POST http://127.0.0.1:$F/_complete/cs_test_1 >/dev/null
for i in $(seq 1 60); do PLAN=$(curl -s $U/gyms/$ID | sed -n 's/^plan //p'); [ "$PLAN" = trialing ] && [ "$(log | q 'len(l["mails"])')" -ge 1 ] && break; sleep 0.25; done
[ "$PLAN" = trialing ] && ok "plan is trialing after the subscription event (delivered before its checkout: retried until the checkout was applied)" || bad "plan: '$PLAN'"
sleep 1.5
HOOKS=$(log | q '" ".join("%s:%s" % (h[0], h[1]) for h in l["hooks"])'); echo "     webhooks: $HOOKS"
echo "$HOOKS" | grep -q "evt_forged:400" && ok "forged signature refused (400)" || bad "forged"
[ "$(log | q 'l["hooks"][-1][1]')" = 400 ] && ok "signature from 10 minutes ago refused (400)" || bad "replay"
[ "$(log | q 'len(l["mails"])')" = 1 ] && ok "one mail for three deliveries of the subscription event" || bad "mails: $(log | q 'len(l["mails"])')"
[ "$(log | q 'l["mails"][0]["Subject"]')" = "Bienvenue sur Crux Pro, Boulderhaus" ] && ok "mail in French: $(log | q 'l["mails"][0]["Subject"]')" || bad "subject"
log | q 'l["mails"][0]["TextBody"]' | sed 's/^/     | /'
log | q 'l["mails"][0]["HtmlBody"]' | grep -q "<strong>Boulderhaus</strong>" && ok "HTML part has the translated markup" || bad "html"
[ "$(log | q 'l["fetches"].count("evt_forged")')" = 0 ] && ok "the forged event was never fetched" || bad "forged fetched"
U2=$(curl -s -o /dev/null -w '%{http_code}' "$U/unsubscribe?e=ada%40example.com&t=00") ; [ "$U2" = 400 ] && ok "unsubscribe link with a wrong tag refused" || bad "unsub $U2"
A=$(printf 'x:a-long-webhook-password' | base64)
[ "$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "authorization: Basic $A" --data '{"RecordType":"Bounce","Type":"HardBounce","Email":"ada@example.com","Inactive":true,"MessageStream":"outbound","ID":1}' $U/postmark/webhook)" = 200 ] && ok "Postmark bounce webhook accepted" || bad "postmark hook"
[ "$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "authorization: Basic $(printf 'x:nope' | base64)" --data '{}' $U/postmark/webhook)" = 401 ] && ok "Postmark webhook with a wrong password refused (401)" || bad "postmark auth"
grep -i "trap\|error" $D/serve.log && { echo "serve log:"; cat $D/serve.log; }
exit $fail
