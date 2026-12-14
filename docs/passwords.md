# Passwords and accounts

What Rails' `has_secure_password` and `generates_token_for` and Devise's `lockable` and `confirmable` give an
app, in three layers:

| Layer | File | What |
|---|---|---|
| core | `scrypt` primitive (`src/db.c`, `src/foreign.c`, `src/crypto.c`) | memory-hard key derivation through the vetted library |
| lib | `lib/password.pure` | stored password hashes, constant-time verify, rehash on cost change, length rule |
| framework | `framework/auth.pure` | signed single-use tokens for reset and confirmation links, lockout after failed sign-ins |

`examples/accounts.pure` puts them together: sign up with a confirmation mail, confirm, sign in with lockout,
forgot password, reset.

## Why scrypt, not argon2id

argon2id is OWASP's first choice, but AWS-LC does not have it, and all crypto goes through AWS-LC behind the
foreign boundary (`docs/foreign.md`): writing argon2 in-tree is the unreviewed crypto the boundary exists to
avoid. AWS-LC has scrypt (RFC 7914, `EVP_PBE_scrypt`), which is memory-hard and OWASP's listed alternative.
bcrypt (Rails' default) is neither in AWS-LC nor memory-hard. PBKDF2 is in AWS-LC but not memory-hard.

## The primitive

`(scrypt password salt cost)` answers 32 bytes, `cost = ln | r << 8 | p << 16` (N = 2^ln). It is total: costs
outside `1 <= ln <= 20`, `1 <= r <= 32`, `1 <= p <= 16`, `r 2^ln <= 2^21` (at most 256 MiB) and `p r 2^ln <= 2^23`
answer `""`, so no stored or typed value can make one call take unbounded memory or time.

- The library computes it (`PURE_CRYPTO=vetted`); `src/crypto.c` has an in-tree scrypt as the oracle (`own`,
  and `check` compares the two on every call). Both pass RFC 7914's vectors (the first 32 bytes of each;
  `password-scrypt-rfc7914` in `lib/password.pure`, run in all three modes).
- Proofs see an uninterpreted function whose result is 32 bytes when the cost is in range and `""` otherwise (the
  range test is written out in bit-vectors in `fx_uf`), so equal inputs give equal hashes, and nothing else is
  assumed.
- It is deterministic, so tests stay pure functions of the code.

Cost on the sandbox Xeon (`pure test`, one hash, `PURE_CACHE=off`):

| N, r, p | memory | time |
|---|---|---|
| 2^17, 8, 1 | 128 MiB | 389 ms |
| 2^16, 8, 2 | 64 MiB | 353 ms |
| **2^15, 8, 3** (default) | 32 MiB | 268 ms |
| 2^14, 8, 5 | 16 MiB | 195 ms |

These are OWASP's equivalent settings. The default keeps 32 MiB per worker during a sign-in. Measure on
Graviton before raising it.

## lib/password.pure

| Function | |
|---|---|
| `(password.hash pw entropy)` | a 52-byte stored hash: `"s"`, the cost (3 bytes), a 16-byte salt drawn from the request's `entropy`, the scrypt output |
| `(password.hash-with pw entropy cost)` | the same at another cost (tests use `(password.cheap)`, N = 16) |
| `(password.verify stored pw)` | 1 if pw made stored. Compares in constant time. A malformed or empty stored hash (`""` for an account that does not exist) is checked against a dummy at the default cost and answers 0, so the time does not reveal whether the account exists |
| `(password.stale stored)` | the hash was made at another cost: rehash at the next sign-in |
| `(password.rule pw)`, `(password.acceptable pw)` | 8 to 1024 bytes (NIST SP 800-63B's minimum; the maximum bounds the work per attempt) |

The cost is stored in the hash, so raising `password.cost` leaves old hashes verifying.

Proved: `password-malformed-refused` (no stored value without the layout verifies anything), `password-eq32-sound`,
`password-head-cost` (the cost round-trips through the header); `wrong-password-anything-verifies` is refuted.

## framework/auth.pure

**Tokens** (`generates_token_for`). `(auth.token purpose uid exp fp)` is `hex(be64 uid ++ be64 exp ++ tag)`, with
`tag = (mac "auth" (blake3 purpose ++ be64 uid ++ be64 exp ++ blake3 fp))` under a runtime-held key
(`pure serve --key auth=FILE`). Nothing is stored. The fingerprint `fp` is what must still hold when the token is
used:

- reset: the stored password hash, so a token works once (the reset changes the hash and so every older
  token) and an old link dies when the password changes another way. 15 minutes.
- confirmation: the email address, so a link sent to an old address stops working when the address changes.
  One day.

`(auth.token-uid t)` reads the id without checking, to look up the fingerprint; `(auth.check purpose t now fp)`
answers `(bad)`, `(expired uid)` or `(valid w)`. `w` is an `auth.who`, a sealed record (only `auth.*` makes one),
so a handler that takes one knows the id and purpose came from a checked token. The tag is compared in constant
time; expiry is only reported for tokens whose tag matched.

**Lockout** (`lockable`). `(auth.sign-in d acct stored pw now policy)` answers:

- `(ok db rehash)`: the password matched; the failures are cleared; when `rehash`, store a new hash.
- `(wrong db left)`: no match, or no account (`stored` = `""`); the failure is counted.
- `(locked retry-ms)`: refused without running the hash, nothing written.

Failures are counted per account name in `~al/ACCOUNT`. `max-failures` within `window-ms` lock for `lock-ms`
(default 10 within an hour, 15 minutes). Count by what the user typed whether or not the account exists, so a
lock says nothing about existence. A lock can be used to keep someone out, so keep it short and put a per-IP
limit in front of sign-in and forgot-password (`lib/ratelimit.pure` in the database, or `pure serve --limit`
with `framework/ops.pure`), as Rails 8's authentication generator does. `(auth.sweep d now policy max)` deletes
records that neither count nor lock, from a `--tick` job.

Proved for every database, account, hash, password, time and policy: `auth-locked-never-signs-in`,
`auth-ok-only-when-matched`, `auth-touches-only-its-key` (no other key changes), `auth-max-failures-lock` (the
failure that reaches the maximum locks the account), `auth-be64-roundtrip`; `wrong-auth-wrong-password-signs-in`
is refuted. Tests cover single use, expiry, purposes kept apart, tampering and the window.

## examples/accounts.pure

A `user` table (`email`, `pw`, `confirmed`) and five flows, each answering the database to commit and the
message to show, with mail queued in the same transaction through `framework/mailer.pure`:

- signup answers "check your email" whether or not the address has an account; the owner of the address gets
  a confirmation link, or a note that someone tried to sign up again.
- signin needs a confirmed address, rehashes stale hashes, and counts failures for unknown emails too.
- forgot answers the same for every address and mails a reset link only to real accounts.
- reset needs a valid reset token for the account's current hash, sets the new hash, marks the address
  confirmed (the link proved it) and clears the lockout.

`accounts-reset-needs-token` proves that a reset that answers `done` had a valid token for the account it
changed.

## Two-factor sign-in

**`lib/totp.pure`** (RFC 4226 HOTP, RFC 6238 TOTP: HMAC-SHA1, 6 digits, 30 s, the settings every authenticator
app reads): `totp.secret`, `totp.uri` (the `otpauth://` URI for a QR code from `lib/qr.pure`), `totp.code`, and
`(totp.match secret typed now last)`, which accepts the current step or one either side, only steps after `last`,
so each code works once, and computes all three steps whatever matches. RFC 6238's and RFC 4226's vectors are its
tests. Proved: a match is always after `last` and within one step of now.

**`framework/mfa.pure`** (devise-two-factor): the secret is stored sealed with `(encrypt "totp" ...)` under a
runtime-held key (`pure serve --key totp=FILE`), bound to its account; enrolment (`mfa.begin`, then
`mfa.confirm` with a first code) leaves two-factor off until a code from the app has worked; ten recovery codes
(`XXXX-XXXX`, 40 random bits, stored only as BLAKE3 hashes, any case and dashes accepted) each work once;
`mfa.recovery-new` replaces them, `mfa.off` removes everything. After the password, an account with two-factor
gets a pending token (`mfa.pending-token`: signed, five minutes, tied to the password hash) instead of a session,
and `mfa.check` takes a code or a recovery code. Wrong codes count toward a lock of their own (`auth.policy`), so
the 10^6 codes cannot be tried. Proved: `mfa-ok-needs-a-factor`; `wrong-mfa-anything-passes` is refuted. The
accounts example asks for the code after the password and tests codes, reuse, recovery codes and expiry.

## The feed app

`examples/app/feed.pure` now stores scrypt hashes. Its old rows held 1,000 rounds of BLAKE3 and a salt; the
migration `users-scrypt` (batched, 1,000 rows a step) cannot see passwords, so it wraps each old hash in scrypt
(`"w"` ++ a scrypt hash of the old hash, OWASP's upgrade for legacy hashes): every row is memory-hard once the
migration has run, and a sign-in that verifies through the wrap stores a plain scrypt hash. Login also locks a
name after 10 failures in an hour (429), counting names with no account. The request record carries the cost
for new hashes: `main` gives `password.cost`, tests a cheap one, as Rails sets `min_cost` in tests.

## Not done

- Breached-password checks (k-anonymity range queries to a service such as Have I Been Pwned) and other blocklists.
- WebAuthn passkeys, and remember-me tokens separate from the session.
- Signing out other sessions on password change: the feed app's sessions are rows, so an app can delete them in
  the same transaction; cookie-only sessions need a per-user generation number in the session data.
