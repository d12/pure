# Payments: Stripe

`lib/stripe.pure` is Stripe as contracts (`docs/effects.md`): every call Crux makes, typed outcomes a program must `case`, form bodies that cannot be mis-encoded, idempotency keys that survive retries, verified webhooks, and events applied at most once. `examples/billing.pure` is gym billing on top of it (Checkout with a trial, subscription state from events, a translated mail when a plan starts), and `tests/billing.sh` runs it live against stand-ins for Stripe and Postmark.

```
; load: lib/bytes.pure lib/codec.pure lib/json.pure lib/stripe.pure
pure serve ... --endpoint stripe=https://api.stripe.com --sign stripe=bearer:STRIPE_SECRET_KEY --key stripe-webhook=WHSEC_FILE
```

The secret key is held by the runtime (`bearer`), and the webhook signing secret is a runtime key (`printf %s "$whsec" > WHSEC_FILE`; a Connect endpoint has its own, under another name). Neither is ever a value, so no response, log, test or backup can carry one. The API version is pinned (`stripe.version`, `2025-10-29.clover`, the version Crux pins), so upgrading the account in the dashboard changes nothing here.

## Calls

Two contracts carry every call: `stripe.read` (GET) and `stripe.write` (POST). They share the request record and the outcome:

```
(rec stripe.req (method bytes) (path bytes) (query bytes) (body bytes) (content-type bytes) (idempotency-key bytes)
  (stripe-account bytes) (stripe-version bytes) (timeout-ms int))
(sum stripe.out
  (ok (obj bytes))                                          ; 2xx: the object, as JSON
  (declined (code bytes) (decline bytes) (message bytes))   ; 402: tell the payer, never retry as is
  (invalid (status int) (code bytes) (param bytes) (message bytes))  ; 400, 404: the request is wrong
  (conflict (type bytes))                                   ; 409 or idempotency_error
  (rate-limited) (auth-failed (status int))
  (not-sent (transport int))                                ; nothing left the machine
  (unknown (transport int) (status int))                    ; timeout, broken connection, 5xx: may have happened
  (nonconforming (status int) (body bytes)))
```

`(stripe.next o)` says what may follow: 0 done, 1 retry the same request later, 2 give up. `stripe-account` is a connected account for Connect calls (`Stripe-Account`), empty for the platform.

Request builders, by what Crux does with them:

| Crux | Builder |
|---|---|
| Gym plans: Checkout for a subscription with a trial, payment links, prices, coupons, invoice previews, subscription quantity changes (walls), billing portal | `stripe.checkout-create`, `stripe.subscription-checkout`, `stripe.line`, `stripe.checkout-get` (expands `payment_intent.latest_charge`), `stripe.checkout-expire`, `stripe.checkout-list`, `stripe.link-create/get/update`, `stripe.price-get/create`, `stripe.coupon-get`, `stripe.invoice-get`, `stripe.invoice-preview`, `stripe.sub-get/update/list`, `stripe.sub-quantity`, `stripe.portal-create` |
| Team dues on Stripe Connect: connected accounts, onboarding, embedded components, direct-charge Checkout, refunds and disputes, Crux's application fee and its refunds | `stripe.account-create/get`, `stripe.account-link`, `stripe.account-session`, `stripe.checkout-create` with an account, `stripe.charge-get`, `stripe.disputes`, `stripe.lost-disputes`, `stripe.refund-create`, `stripe.fee-get`, `stripe.fee-refund` |
| Events: webhooks re-fetched by id, the hourly poll | `stripe.event-get`, `stripe.events-since` |

Bodies are built from `stripe.params`, a sealed record: `(stripe.p k v)`, `(stripe.pi k n)`, `(stripe.pb k b)`, `(stripe.meta k v)`, `(stripe.at "line_items" 0 "price")` for `line_items[0][price]`, joined with `stripe.p+`, `stripe.p3` or `stripe.all` (linear time; empty parameters vanish). Every key and value is percent-encoded exactly once when the parameter is made, and nothing else can make one, so a body is never encoded twice or not at all. Ids in paths are percent-encoded too (`sub_1/../x` stays one path segment).

Objects are read from the `ok` body with typed readers over `lib/json.pure`: `stripe.session-of`, `stripe.sub-of` (status, customer, the plan item's id, price, quantity and period end, the trial end, cancel at period end), `stripe.account-of` (charges and payouts enabled, requirements due, disabled reason), `stripe.charge-of`, `stripe.url-of`, `stripe.secret-of`, list helpers. An id that may come expanded (`payment_intent`, `customer`, `latest_charge`) reads as its id either way (`stripe.ref`).

## Idempotency

A write that may have happened (`unknown`) or did not (`not-sent`, `rate-limited`) is retried as the same write: `stripe.again` copies the request, and the claim `stripe-again-same-key` proves the key, the body and the account are unchanged. Stripe answers a replayed key with the first answer for 24 hours, so a retry cannot make a second session, refund or account. `(stripe.key "billing-checkout" job-id)` makes a key from what the write is for, never from the attempt; `examples/billing.pure` uses the job's id, so a run interrupted mid-call (the job comes back with `interrupted` set) sends the same key again. Contrast mail (`docs/mail.md`), which has no such key and is sent at most once.

`tests/billing.sh` checks this live: the stand-in makes the first Checkout Session and then answers 500, as a crash after Stripe's commit would; the job retries with the same key and gets the same session. One session made, two calls.

## Webhooks and events

```
(stripe.verify "stripe-webhook" (http.header r "stripe-signature") body now-ms)  ->  (hook (h stripe.hook)) | (refused (why bytes))
```

The header is `t=<unix s>,v1=<hex HMAC-SHA256 of "t.body">[,v1=...]`. `stripe.verify` computes the HMAC with `(mac key ...)` and `stripe.check` decides: some `v1` equals it (each compared in constant time, so a rotation with two secrets works), `t` is within 300 s of now, the body is JSON with an `evt_` id. Only then is there a `stripe.hook`, a sealed record carrying the event's id, type and account. Its fields are sealed, so an app cannot make one any other way.

Crux believes nothing in a webhook body beyond the id: it fetches the event from Stripe and applies that. The library has the same shape. `stripe.events` is a third contract whose mold makes a `stripe.event` (sealed too) only from a body the API returned, with `gone` for a 404 (Stripe has no such event: the webhook was not Stripe's). Readers `stripe.event-sub`, `stripe.event-charge`, `stripe.event-charge-id` and `stripe.object` read its `data.object`.

Events are applied at most once: `stripe.mark` writes `~se/<event id>` in the same transaction that applies the event, and `stripe.seen` checks it. The pattern in `examples/billing.pure`:

```
(def process ((d db) (e stripe.event) now (c config)) applied
  (if (stripe.seen d e) (make applied done d)
    (case applied (apply d e now c) (later () (make applied later))
      (done (d2) (make applied done (stripe.mark (db-del d2 (pending-key (stripe.event-id e))) e))))))
```

`later` is Crux's "nothing it is about is known yet": a `customer.subscription.created` that arrives before its `checkout.session.completed` is not marked, and its job retries until the checkout has been applied. The live test delivers them in that order.

## Claims

| Claim | What it says | Time |
|---|---|---|
| `stripe-again-same-key` | a retried request has the same idempotency key, body and account | 0.0 ms |
| `stripe-answered-shape` (summary) | reading a response: only a 2xx is `ok`, every 5xx is `unknown` | 11.3 s |
| `stripe-timeout-unknown`, `stripe-5xx-unknown` | a timeout, a broken connection or a 5xx is never taken as done or as a final refusal | 60, 16 ms |
| `stripe-unsent-retry` | transport 1 or 4: retry | 15 ms |
| `stripe-declined-final` | a decline is never retried as is | 0.1 ms |
| `stripe-done-only-2xx` | `stripe.next` says done only for a response with a 2xx | 15 ms |
| `stripe-sig-needs-fresh-t`, `stripe-sig-needs-tag` | a signature is accepted only with `t` within the tolerance and a `v1` equal to the HMAC, for every header, tag and time | 0.1 ms |
| `wrong-stripe-fresh-a-minute` | refuted: the tolerance is not a minute | 0.0 ms |
| `stripe-mark-seen` | marking is what `stripe.seen` reads | 0.0 ms |
| `billing-unverified-changes-nothing` | a webhook whose signature does not verify changes no key: no job, no marker, no state | 0.5 ms |
| `billing-event-at-most-once` | an event already applied is applied again as nothing at all, for every database, event and time | 0.9 ms |
| `billing-applied-is-marked` | applying an event marks it | 0.5 ms |
| `billing-hook-never-writes-state` | plan state (`gs/...`) is never written by the webhook request, only by an event fetched from Stripe | 0.1 ms |
| `wrong-billing-every-ref-names-a-gym` | refuted: a checkout reference names a gym only for a positive id | 0.3 s |

Own solver, z3 on PATH as the fallback, sandbox Xeon: `pure prove lib/bytes.pure lib/codec.pure lib/json.pure lib/stripe.pure`, and for the app `PURE_PROVE_ONLY=billing pure prove $(head -1 examples/billing.pure | cut -d' ' -f3-) examples/billing.pure` (the prefix skips re-proving every library loaded with it). The billing claims are cheap because `stripe.check` is made opaque by a summary: they hold for whatever it decides. `stripe.sig-t` and `stripe.sig-has` (loops over the header) are made opaque by summaries, so the signature claims are about the decision built on them; `mac` is outside the proof fragment, so the webhook claims take the HMAC as a parameter and hold for every value of it.

## Live test

`tests/billing.sh` (python3 only) serves `examples/billing.pure` with `--tick` against `tests/billing-fakes.py`, plain-HTTP stand-ins that check the bearer key, `Stripe-Version`, the form body (parsed by `urllib.parse`), idempotency keys (same key and body: the first answer replayed; same key, other body: `idempotency_error`), Postmark's server token, and sign webhooks with Python's `hmac`:

```
ok   checkout session created: https://checkout.stripe.test/c/pay/cs_test_1
ok   Stripe answered 500 after making it; the retry with the same idempotency key got the same session (1 made, 2 calls)
ok   plan is trialing after the subscription event (delivered before its checkout: retried until the checkout was applied)
     webhooks: evt_sub_test_1:200 evt_cs_test_1:200 evt_sub_test_1:200 evt_forged:400 evt_sub_test_1:400
ok   forged signature refused (400)
ok   signature from 10 minutes ago refused (400)
ok   one mail for three deliveries of the subscription event
ok   mail in French: Bienvenue sur Crux Pro, Boulderhaus
ok   HTML part has the translated markup
ok   the forged event was never fetched
...
```

Not tried against Stripe's test mode (no account in the sandbox).

## Limits

- **A Checkout redirect takes a job and a poll.** Request flows cannot take a `db` (`docs/effects.md`), so a handler cannot create a session and answer with its URL in one request while also recording it. `examples/billing.pure` queues a job and the page polls `GET /gyms/ID` (the tick runs within `--tick-ms`, 100 ms by default). Crux's dues Pay now also locks the charges while it creates the session; both want request flows with a `db`.
- Stripe's webhook payload is not parsed beyond id, type and account; everything else comes from the fetched event.
- The list endpoints are read one page at a time (`has_more`, `starting_after` is an ordinary parameter).
