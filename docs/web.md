# The web framework: templates, JSON, cookies, sessions and CSRF

The framework (`framework/`, Pure only) sits on the language (`src/`, `lib/`); `docs/architecture.md` draws the line. This document covers what an app gets on top of `framework/http.pure`: HTML templates, JSON, forms, cookies, signed sessions and CSRF protection. `examples/app/feed.pure` uses all of them.

```
; load: lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/session.pure
pure serve lib/bytes.pure lib/json.pure framework/http.pure framework/html.pure framework/session.pure app.pure main \
  --frame http.framer --trap http.trap --db DIR --key session=KEYFILE      # head -c 64 /dev/urandom > KEYFILE
```

## What the language provides

Two small, protocol-neutral pieces of the core carry the guarantees below.

**Sealed fields.** A record field whose name starts with `_` is sealed: only definitions in the record's module (the record's name up to its first `.`, then `.`) defined in the record's own file may build the record with `new` or read that field. Until December 2026 the name was enough, so any file could add an `html.raw` that built `html` from raw bytes; now such a definition is refused at load (`html.raw: html has sealed fields; only html.* definitions in framework/html.pure may build it`), and so is one added by an edit or a reload (`tc_file` in `src/types.c` reads `def_file` and a reload's `rl_own`). The type checker enforces it (`src/types.c`), so it holds for every program, and an edit that breaks it is rejected like any type error. `html`, `json` and `session` use it: every value of those types was made by their own constructors.

**Runtime-held keys.** `(mac name msg)` is HMAC-SHA256 of `msg` under the key the runtime holds for `name` (`src/db.c`, using `src/crypto.c`). `(mac-sha1 name msg)` is HMAC-SHA1 under the same key, only for tokens another system fixed on SHA-1 (a port verifying Rails' `message_verifier` links). `pure serve --key NAME=FILE` loads the key before the workers fork. The key is never a value: nothing returns it, so no response, log line, database row or backup can carry it. A name with no key traps under `pure serve` (and says which `--key` is missing); `pure test`, `run` and `prove` use a fixed public key derived from the name, so tests are pure functions of the code and never need the production secret. The same holds for signing keys: a `--key` file in PEM (an EC P-256 private key, PKCS#8 or SEC1) is a signing key, `(sign name msg)` is ES256 over `msg` (64 bytes, `r || s` as JOSE wants it; `k` from RFC 6979, so a signature is a function of the key and the message and needs no entropy) and `(public-key name)` is the public point (65 bytes, `04 X Y`). They are for JWTs the app must sign (VAPID for Web Push, the client secret of Sign in with Apple). Outside `pure serve` they use a P-256 key derived from the name. The arithmetic is in `src/crypto.c`, constant time (masked Montgomery reductions, complete addition formulas, a 4-bit window read by scanning the whole table), and `make tls-check` checks it against RFC 6979, NIST CAVS ECDH and RFC 8291 vectors and RS256 against OpenSSL. Like `blake3`, `mac` is outside the proof fragment: a claim that reaches it answers `outside fragment`, which is why the claims below are about the code around it.

## HTML templates (`framework/html.pure`)

A template is a function returning `html`; partials and layouts are functions too, so an edit to a partial reruns exactly the tests that rendered it.

| | |
|---|---|
| `(html.text s)` | text, `& < > " '` as entities |
| `(html.el tag attrs body)`, `(html.void tag attrs)`, `(html.tag tag body)` | elements; tag names reduced to `[a-z0-9-]` |
| `(html.attr name value)`, `(html.flag name)`, `html.attrs+`, `html.attrs3`, `html.no-attrs` | attributes; values escaped |
| `html.cat` ... `html.cat6`, `(html.join (arr html))`, `html.int`, `html.empty` | composition, linear |
| `(html.doc title head body)`, `(html.form action csrf-token body)`, `html.input`, `html.hidden`, `html.button` | documents and forms |
| `(html.page status h)` | the `http.response` (`text/html; charset=utf-8`, `nosniff`) |
| `(html.style css)` | an inline `<style>`; every `<` is written `\3c ` (the same character inside a CSS string; nowhere else valid), so any bytes are safe |
| `(html.json-script type s)` | an inline JSON or JSON-LD `<script>` (`application/json`, `application/ld+json`; any other type becomes `application/json`); every `<` is written `\u003c` |
| `(html.script code pin)`, `(html.pin code)`, `(html.csp-hash pin)` | an inline `<script>`: rendered only when `pin` is the base64 SHA-256 of `code` and `code` holds no `</` or `<!--`; otherwise a script that throws, naming the right pin. The pin is the CSP hash, so `(html.csp-hash pin)` goes straight into a `content-security-policy` `script-src`. |

**No XSS by construction.** There is no raw-HTML constructor, and `html`'s field is sealed, so an application cannot put unescaped bytes into a page at all. Inline code has its own builders (above): CSS and JSON from any bytes are escaped so they cannot end their element (`html-style-no-lt`, `html-json-no-lt` proved; `html-style-every-byte` tested), and a script runs only with a pin written beside it, so data cannot reach a script by accident (the pin is a constant; computing it from data is a deliberate act, like any other bypass of a sealed type). Before December 2026 inline style and script went through `html.text`, which escaped `> " '` and broke them: a port of a real marketing page differed in 50 to 69% of its pixels (`docs/porting.md`). Every byte of data reaches the output through `html.esc`, `html.name` or the URL filter:

- text and attribute values: `& < > " '` become entities;
- tag and attribute names: only `a-z 0-9 -` survive, so a name cannot close a tag or open a comment;
- attributes named `on*` or `srcdoc` are renamed `x-on*`, `x-srcdoc`: data never becomes script through an attribute;
- in URL attributes (`href src action formaction poster cite data background ping manifest`), a value whose scheme is not `http`, `https`, `mailto` or `tel` becomes `#`, so there are no `javascript:` or `data:` links. A value with no scheme (a path, query or fragment) is kept.

Proofs (`PURE_PROVE_ONLY=html- build/pure prove lib/bytes.pure framework/http.pure framework/html.pure`): `html-escape-no-specials` (for every byte, its escape has no `< > " '`, and `&` only as the first byte of an entity), `html-escape-keeps-others`, `html-name-safe` (every byte of a cleaned name, every length), `html-no-event-attrs` (every length). What is not proved is that `html.esc` assembles those pieces correctly for strings of every length: its output byte k is found by a binary search inside a `bytes` element body, which is outside the fragment until function summaries land (gap 1 in `docs/dogfood.md`). A test runs every three-byte string with `&` in the middle (65,536 of them) through the same check instead.

**Cost.** Escaping and joining are linear: prefix sums of the pieces' widths in lg n passes, then one binary search per output byte (`bytes.scan-sum`, `bytes.locate`, `bytes.join` in `lib/bytes.pure`). Text with nothing to escape is returned as it is. The feed's signed-out home page renders at 20,400 req/s on one worker (sandbox Xeon, `build/http_load PORT / 16 3`), against 48,100 for the JSON `/users/ada`.

## JSON (`lib/json.pure`)

JSON is a data format, not a web one, so it lives in the standard library.

**Writing.** `json` values are sealed and made only by `json.str`, `json.int`, `json.bool`, `json.null`, `json.obj` (of `json.fields`, built with `json.f` and `json.f+`), `json.arr` (of `json.items`: `json.e`, `json.e+`) and `json.list` (an `(arr json)`, joined in linear time). So every `json` is well-formed. Strings escape `"` `\` and control bytes, and also `< > &` (as `<`...), so JSON can sit inside a `<script>` element; a string that is not valid UTF-8 has each byte above 127 replaced by `�`. Proved: the escape of every byte is valid inside a JSON string (`json-escape-valid`, by running the validator on it), contains no raw `< > &` or control byte, and has `"` only after a backslash.

**Reading.** `json.valid` is a strict RFC 8259 validator: one pass, an int state (mode, depth, a stack of 40 object/array bits, UTF-8 state). The readers take the document and an index and return an index, so nothing is copied or built into a tree (Pure has no recursive types): `(json.field s 0 "user")`, `(json.at s i 3)`, `json.length`, `json.kind`, `json.str-at` (decodes escapes and surrogate pairs; a lone surrogate becomes U+FFFD), `json.int-at` (canonical integers that fit 64 bits, else the default), `json.bool-at`, and `json.get-str` / `json.get-int` for top-level members. To go through a whole array or object, `json.elements s at` gives every element's position and `json.entries s at` every key and value position (`[k0 v0 k1 v1 ...]`; `json.size` counts the members), each in one pass: a loop over `json.at` walks from the start every time, which is quadratic. Counting the 200,000 objects of a 15 MB array that carry a tag (with `json.elements` and `json.field`) takes 0.24 s at 58 MB, against 0.40 s for Python's `json.load` (sandbox). Validate once at the edge: the feed answers 400 to any `application/json` body that `json.valid` rejects, before routing. Duplicate member names: the first wins. Decoding 1 MB of escaped string and validating 2 MB takes about 0.7 s in all (sandbox).

**Canonical JSON** (`json.canonical s`, RFC 8785/JCS), for signatures over JSON such as a render spec in a signed URL:
- **Form:** members sorted by name, no white space, strings escaped only where `JSON.stringify` escapes them, and numbers printed as ECMAScript prints them (`1.50` gives `1.5`, `1e21` gives `1e+21`, `1E-7` gives `1e-7`, `-0` gives `0`).
- **Invalid input:** `""` for a document `json.valid` refuses.
- **Name order:** names sort by the bytes of their decoded UTF-8, which is code point order. RFC 8785 sorts by UTF-16 units, and the two orders differ only between names holding U+E000 to U+FFFF and names holding characters beyond U+FFFF.
- **Checked:** on 300 random documents (nesting, escapes, emoji, U+2028, floats such as `5e-324`, `1e300`, `2^53`, compact and indented input), it is byte-identical to Node's `JSON.stringify` with keys sorted at every level.
- **How:** it uses no recursion. Every token gets a sort key from the ranks of the members that enclose it, and one `order-bytes` sort puts them in canonical order.
- **Speed:** 0.32 s for a 1.1 MB document. Python's C `json` takes 0.04 s for `dumps(sort_keys=True)`. That is plenty for signing specs, and slow for bulk data.

## Forms (`framework/http.pure`)

`(http.form body name)` and `(http.query req name)` return a decoded value; `http.form-raw` the encoded one. `http.pct-decode` is linear (it was quadratic in the feed): `%XY` with two hex digits is a byte, `+` a space, and anything else, a stray `%` included, is kept. `http.is-form`, `http.is-json`, `(http.redirect location)` (303).

## Cookies, sessions and CSRF (`framework/session.pure`)

**Cookies.** `(cookie.get req name)`, `(cookie.set res name value max-age)`, `(cookie.clear res name)`. Every cookie is `Path=/; HttpOnly; Secure; SameSite=Lax`. Names are reduced to token characters and values to cookie-octets, so neither can end the attribute list or split the header (proved for every length: `cookie-name-safe`, `cookie-value-safe`).

**Signed sessions.** A session lives in a cookie: `hex(payload) "." hex(tag)`, where payload is a 16-byte session id, the expiry (ms) and the application's data, and tag is `(mac "session" ("cookie " ++ name ++ "=" ++ payload))`. The cookie's name is signed with it, so a value cannot be moved to another cookie. `session` is sealed: it is made only by `session.new` (a fresh id from the request's entropy) and by `session.decode`, after the tag matched in constant time (`session.eq32`: no early exit; proved sound) and the expiry is in the future. A handler that receives a `session` can trust its data. The data is signed, not encrypted: store an id or token, not a secret. Forging a cookie means computing HMAC-SHA256 under a key no program can read. Tests flip every hex digit of a cookie and alter its data: each is rejected.

**CSRF.** `(session.check req name)` (or `session.decide` over the request's parts) classifies a request before any handler runs:

| | safe method (GET, HEAD, OPTIONS) | unsafe method |
|---|---|---|
| no valid session cookie | `(anon)` | `(anon)`, or `(forbidden)` if `Sec-Fetch-Site: cross-site` |
| valid session | `(user s)` | `(user s)` only with the session's token and not cross-site; else `(forbidden)` |

The token is `(mac "session" ("csrf " ++ sid))`, masked with a fresh pad on every render (so it differs in every page, against BREACH), and travels as the form field `authenticity_token` (`html.form` adds it) or the header `x-csrf-token`. An anonymous request carries no ambient authority, so it needs no token; SameSite=Lax and the cross-site check cover login CSRF. Proved: `csrf-unsafe-needs-token` (the table above, for every session and flag), `csrf-mask-roundtrip`.

**In an app.** The feed runs `session.decide` in `handle`, before routing, and answers 403 to `(forbidden)`; a handler is only reached with `(anon)` or `(user s)`. Its cookie session holds the same token as a bearer session, so logout (which deletes the token's database row) ends both, and the cookie is only a signed, expiring carrier for it.

## Not yet

- Key rotation: verifying with a second key (`--key session.old=FILE`) while signing with the new one.
- Encrypted cookies: the `encrypt`/`decrypt` primitives exist now (`docs/encryption.md`); the cookie format does not use them yet.
- Whole-string claims for `html.esc` and `json.quote`, and claims about handlers that call `mac`, wait for function summaries and uninterpreted primitives in the prover.
- Per-form tokens, and a nonce-based Content-Security-Policy header with the `html.doc` it pairs with.
