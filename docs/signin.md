# Sign in with Google and Apple

Status: built. `(sig-verify key msg sig)` in the core (`src/db.c` over `src/crypto.c`), JWTs in `lib/jwt.pure`, OpenID Connect for Google and Apple in `framework/oidc.pure`, and `examples/signin.pure`, an app that signs in the way Crux does. This is gap 2 of `docs/crux-gaps.md`: Crux has no passwords; every account signs in with Google or Apple (OmniAuth), on the web and in the native shells.

## What the person sees

The same as in Crux: "Sign in with Google" opens Google's account picker (`prompt=select_account`), "Sign in with Apple" Apple's sheet, and they come back signed in to the page they were on (`?return_to=`). A failed or cancelled sign-in lands on `/login?sign_in_failed=1`. A Google and an Apple account with the same verified email are one Crux account.

## The flow

```
GET  /login/google?return_to=/app/gyms/12
  -> 303 https://accounts.google.com/o/oauth2/v2/auth?client_id=..&redirect_uri=..&response_type=id_token
         &response_mode=form_post&scope=openid%20email%20profile&state=S&nonce=N&prompt=select_account
     set-cookie: oidc_state=<signed: state id, expiry (10 min), "google\n/app/gyms/12">; SameSite=None; Secure; HttpOnly
POST /auth/google/callback   (the provider's form_post: state, id_token; Apple adds code, and user on the first sign-in)
  -> verify, find or create the account, set the session cookie, clear oidc_state, 303 /app/gyms/12
```

Crux uses the authorization-code flow (OmniAuth): the callback exchanges the code with the provider before it can sign anyone in. Here both providers post the **ID token** straight to the callback (`response_type=id_token` for Google, `code id_token` for Apple, `response_mode=form_post`), so the callback is one database transaction with no outgoing call on the request path, and Google needs no client secret at all. The token is as trustworthy as one from the code exchange because it is verified against the provider's published keys, and the nonce binds it to this sign-in.

What `oidc.callback` checks, in order (a failure names its reason, `oidc.why-name`):

1. the `oidc_state` cookie: its MAC (`session.encode` under the runtime's `session` key) and expiry; it names the provider being called back;
2. the form's `state` equals the cookie's, in constant time (login CSRF: someone else's sign-in cannot be posted into this browser);
3. no `error` from the provider (the person cancelled);
4. the ID token (`jwt.verify`): three base64url parts with JSON objects; `alg` RS256 or ES256 only, and the key with the token's `kid` in the provider's JWKS has the matching type (so `none`, HS256 and key confusion are refused); `(sig-verify key input sig)`; `iss` (Google's two spellings, or Apple's), `aud` equal to (or, as an array, containing) the app's client id, `exp` in the future and `iat` not, within 60 s; and the `nonce` equal to `hex(mac session ("oidc nonce " ++ state id))[0:32]`, which only this server can compute for this state, so a token captured from another sign-in cannot be replayed.

The answer is `(signed-in who return-to)` with a sealed `oidc.identity` (provider, `sub`, email, whether the provider verified it, name, Apple's code), or `(failed why)`. The return path is kept only if it is a local path (`/x`, not `//host`, `/\host` or a URL).

The callback is a cross-site POST, so the state cookie is `SameSite=None` (it must come back on it; Crux needs `OmniauthFormPostResubmit` for the same reason with Lax cookies), and the app routes it before `session.check`, whose CSRF rule would refuse it. The state check is its CSRF protection.

## Keys: fetched by a job, kept in the database

Google rotates the keys that sign its ID tokens and Apple may; both publish them as JWKS (`https://www.googleapis.com/oauth2/v3/certs`, `https://appleid.apple.com/auth/keys`). The callback never fetches: the app's `--tick` entry does, through the contracts `oidc.google.keys` and `oidc.apple.keys` (`docs/effects.md`), and keeps the document in the database (`~oidc/k/NAME`).

- `(oidc.due d p now)`: time to fetch (every hour; Google publishes a new key well before it signs with it).
- `(oidc.fetching d p now)` is committed before the call leaves (the tick's outbox): other workers do not start the same fetch, and a lost call is retried in a minute.
- `(oidc.after-keys d p outcome now)` stores a document whose `keys` array is non-empty; any other outcome keeps the old keys (the mold refuses an empty or malformed document, so a bad answer cannot wipe working keys).
- A token signed by a key the database does not have yet fails with "no key", and `oidc.refresh-soon` brings the next fetch forward, but to no sooner than a minute after the last one, whatever clients send.

## Apple: the client secret, the code and revocation

Apple wants apps to revoke a person's token when they delete their account (Crux's `AppleTokenRevocation`), which needs a refresh token, which needs the authorization code exchanged with a **client secret**: an ES256 JWT (`iss` team id, `sub` service id, `aud` `https://appleid.apple.com`, 5 minutes) signed with the app's key from Apple. `(oidc.apple-secret app now)` builds it with `jwt.es256`, whose signature is the core's `(sign "apple" input)` (PR 77): the key is `pure serve --key apple=AuthKey_KEYID.p8` and is never a value. The example enqueues the exchange as a job in the sign-in's own transaction; the job posts `oidc.apple-token-req` and stores the refresh token on the identity. Codes are single use and expire in minutes, so an interrupted exchange is not retried. `oidc.apple-revoke-req` is the revocation call, for account deletion.

## Guarantees

Proved for every input (own solver; times on the sandbox Xeon):

| Claim | Statement | Time |
|---|---|---:|
| `jwt-accept-needs-all` | `jwt.judge` accepts only when the token is well formed, the algorithm allowed, the key found, the signature valid, issuer and audience right, the time window live and the nonce equal | < 1 ms |
| `jwt-bad-signature-refused` | no valid signature, no acceptance, whatever else holds | < 1 ms |
| `oidc-bad-token-never-signs-in` | for every provider, cookie, state and form, a refused token never gives an identity | 7.4 s |
| `oidc-no-cookie-never-signs-in` | without this sign-in's own (unexpired, MAC-checked) state cookie, nothing signs in | 75 ms |
| `oidc-cancelled-never-signs-in` | a sign-in cancelled at the provider never signs in, even with a valid token in the form | 2 ms |
| `signin-failed-writes-no-account` | in the app, a failed sign-in changes no key of the user or identity tables | 338 ms |
| `signin-failed-goes-to-login` | and answers the redirect to the login page | 3 ms |
| `wrong-jwt-expiry-ignored`, `wrong-oidc-good-token-always-signs-in` | deliberately false; refuted | |

The structural guarantee is the sealed `oidc.identity`: only `oidc.*` definitions can make one, and the only one that does is `oidc.decide`, on an `ok` verdict. The app makes sessions from identities, so no code path in it can create a session for an account without a verified token. `sig-verify` itself is an uninterpreted function in proofs (like `mac`): the claims are about what the program does with its answer.

Tests: `lib/jwt.pure` checks ES256 round trips (a token signed with `(sign "idp" ...)` verifies against `jwt.es256-jwk "idp"`), RS256 against a token and key made with OpenSSL, and refusals for every reason (expired, early, wrong nonce, wrong key, unknown kid, tampered signature, wrong audience and issuer, `alg: none`, HS256, an ES256 kid presented as RS256). `framework/oidc.pure` runs whole sign-ins: the redirect, the cookie, the callback, every refusal, the key cache cycle and the Apple secret (verified against the public half of the test key). `examples/signin.pure` signs in with Google, signs in again (same account), links an Apple sign-in by verified email, refuses a forged token without writing anything, brings a key fetch forward on an unknown kid, honours `return_to`, answers `/me`, and walks Apple's code exchange through the job.

Live, with `pure serve --files` on a fake build: `/login/google` answers the 303 with the authorize URL above and the `oidc_state` cookie, and with `--tick work` and the two `--endpoint`s the job fetched both providers' real JWKS over the in-tree TLS client into the database within seconds; all five live keys (3 Google, 2 Apple, RSA-2048) parse into `sig-verify` keys. A full sign-in against Google and Apple needs a registered client id and Apple key, which the sandbox does not have.

## Running it

```
pure serve lib/bytes.pure lib/table.pure lib/json.pure lib/codec.pure lib/jwt.pure lib/jobs.pure framework/http.pure \
  framework/html.pure framework/session.pure framework/assets.pure framework/oidc.pure examples/signin.pure main \
  --frame http.framer --trap http.trap --db DIR --tick work --config examples/signin.conf --files public=PATH/TO/public \
  --key session=KEYFILE --key apple=AuthKey_KEYID.p8 \
  --endpoint oidc.google=https://www.googleapis.com --endpoint oidc.apple=https://appleid.apple.com
```

`examples/signin.conf` holds the client ids, Apple's team and key ids and the base URL (the callback URLs registered with each provider are `BASE/auth/google/callback` and `BASE/auth/apple/callback`).

## Not done

- The native shells' sign-in (Crux's `AppSignInToken` hand-off from the sign-in browser to the app's web view) is app code over `mac`; not in the example.
- Account deletion calling `oidc.apple-revoke-req` (the request is built and tested; no deletion route in the example).
- RSA-PSS and P-384 tokens (neither provider uses them).
