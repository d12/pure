# Mail: Postmark, HTML templates, translations

`lib/postmark.pure` is Postmark as contracts; `framework/email.pure` is HTML email on the web framework's safe HTML layer and `framework/i18n.pure`; `tools/erb2pure.py` ports Rails mail templates and their translations to Pure mechanically. `framework/mailer.pure` (plain text over Gmail, `docs/jobs.md`) stays for apps that send from a Google account.

```
; load: lib/bytes.pure lib/table.pure lib/codec.pure lib/json.pure lib/jobs.pure lib/postmark.pure lib/time.pure lib/tzdata.pure lib/tz.pure framework/http.pure framework/html.pure framework/i18n.pure framework/email.pure
pure serve ... --endpoint postmark=https://api.postmarkapp.com --sign postmark=header:X-Postmark-Server-Token:POSTMARK_API_TOKEN --key unsubscribe=KEYFILE
```

`--sign NAME=header:HEADER:ENVVAR` (new in `src/client.c`) sends a fixed token in a header of its own, as Postmark wants; like `bearer`, the token never becomes a value.

## Postmark

`postmark.send` and `postmark.batch` (up to 500 messages) take a `postmark.msg`:

```
(rec postmark.msg (from bytes) (to bytes) (subject bytes) (html bytes) (text bytes) (stream bytes) (tag bytes) (reply-to bytes)
  (track-opens int) (unsubscribe bytes))
```

`postmark.json` renders it through `lib/json.pure`, so no field can break out of its string (a test feeds `"},"Bcc":"..."` and CR LF). An `unsubscribe` URL becomes `List-Unsubscribe` and `List-Unsubscribe-Post: List-Unsubscribe=One-Click` (RFC 8058). The stream defaults to `outbound`.

Outcomes: `sent (id)`, `inactive (to)` (ErrorCode 406: Postmark suppressed the recipient; never retry), `rejected (code message)`, `auth-failed` (401 or ErrorCode 10), `rate-limited`, `not-sent (transport)`, `maybe-sent (transport status)` (timeout, broken connection, 5xx), `nonconforming`. The batch's `answered` carries each message's ErrorCode and MessageID in order.

Webhooks: `postmark.event-of` reads Bounce (`Inactive` says whether Postmark suppressed it), SpamComplaint, Open, SubscriptionChange (suppressed or reactivated) and anything else as `other`. Postmark authenticates its webhooks with HTTP basic auth in the URL; `postmark.webhook-ok` checks the password in constant time and refuses everything when the configured one is shorter than 16 bytes.

## HTML email

A template is a function returning `html`, like a page. Layout, footer and button are code:

```
(email.layout subject body footer)            ; html.doc with Crux's mail stylesheet
(email.footer reason unsub-url unsub-label address-lines)
(email.button url label) (email.br) (email.gap)
(email.msg (new email.head from to subject stream tag unsubscribe) doc)  ->  postmark.msg, its text part derived
```

**Translated strings with markup.** Crux's translations hold `<strong>`, `<b>` and `<a href="%{url}">`. `(email.rich tpl args)` renders a catalog string (`framework/i18n.pure`: `%1`..`%9`, `%%`, plural forms) with exactly that markup and no more: `<strong> <b> <em> <i> <u>` without attributes, `<br>`, and `<a href="%N">` whose href is argument N, filtered by `html.attr` (no `javascript:`). Any other tag is dropped and its text kept; every byte of text and every argument is escaped. So a translator can bold a word or place a link but cannot add markup, and a value is never escaped twice. Elements do not nest (Crux's strings do not nest them).

**The text part** is `(email.text-of html)`: tags removed, `<br>` and block ends become line breaks, `<li>` a dash, a link `label (url)` (unless the label is the URL), the entities `html.esc` writes decoded, `<head>`, `<style>` and `<script>` dropped, at most one empty line. A template is written once; Crux's 68 `.text.erb` files are not needed.

**Unsubscribe links**: `(email.unsubscribe-url base addr)` carries the address and the HMAC of it under the runtime key `unsubscribe`; `email.unsubscribe-ok` checks it in constant time. `examples/billing.pure` serves `GET /unsubscribe`.

**Suppression**: `(email.on-event d e)` records bounces Postmark made inactive, complaints and unsubscribes per stream (`~ms/STREAM/ADDRESS`) and removes them on a reactivation; `email.start` skips a suppressed recipient. Crux suppresses sales mail on bounce and keeps transactional mail going: those are two streams.

## Delivery

```
(email.deliver-later d now m)         ; in the caller's transaction: the mail exists iff the change it reports committed
(email.owns j) (email.start d j)      ; in the --tick entry: (send call db) | (skip db)
(email.after d j outcome now)         ; record the outcome
```

At most once, as `framework/mailer.pure`: once a send may have reached Postmark (`sent`, `maybe-sent`, `nonconforming`) the job is final, and a run that follows an interrupted one never sends. `not-sent`, `rate-limited` and `auth-failed` retry with backoff, up to 8 runs; `inactive` is done; `rejected` goes to the dead set.

| Claim | What it says | Time |
|---|---|---|
| `email-may-have-sent-is-final` | for every outcome that may have sent, the job leaves the queue | 28 ms |
| `email-interrupted-never-sends` | a run after an interrupted one never sends | 1.3 s |
| `email-inactive-not-retried` | an inactive recipient is never retried | 0.7 ms |
| `email-suppressed-never-sent` | a recipient suppressed on the message's stream is never sent to | 0.4 s |
| `postmark-no-response-not-sent`, `postmark-timeout-maybe-sent`, `postmark-5xx-maybe-sent` | the outcome keeps "not sent" and "may have been sent" apart for every raw response | 0.2–1.1 s |
| `postmark-sent-only-200`, `postmark-inactive-never-sent` | `sent` only from a 200; `inactive` never counts as sent | 0.2 s |
| `postmark-short-password-refuses` | a short or empty webhook password refuses every request | 0.6 s |

## Porting templates

```
python3 tools/erb2pure.py RAILS_ROOT OUT [TEMPLATE.erb ...]
```

ports every HTML mail template under `app/views/*mailer*/` and the translations it uses (`config/locales/frontend/splash/email_<name>/<lang>.yml`, Crux's layout) to one `.pure` file per template plus `catalogs.pure` for the shared strings:

- HTML elements and attributes become `html.el` / `html.void` / `html.attr` (inline styles kept, URL attributes filtered), text `html.text` with whitespace collapsed.
- `<%= email_t("intro", gym: @gym_name) %>` (and `trial_t`, `trial_html`, the `*_common_t` helpers) becomes `(email.rich (N.tr loc (make N.t intro)) (arr ...))`. Each key used becomes a variant of the template's sum and each locale a catalog function, `%{gym}` becomes `%1` by the English string's order, `count:` plurals become `|`-separated forms in the locale's CLDR order for `i18n.choose`. A missing key in any catalog would not compile.
- `@var` and `@var.attr` become bytes fields of the template's args record; `if`/`unless`/`elsif`/`else` and `c ? a : b` become `if` over fields.
- What it cannot translate (partials, loops, other helpers, statements) becomes an argument named after the Ruby it replaces, with that Ruby in a comment, so the output always type-checks and only logic is left to port by hand.
- Each catalog gets a test per locale that every string is well formed (`i18n.ok`: each `%N` names an argument, plurals have the locale's forms), and each template a test that it renders.

On Crux (sandbox Xeon, a few seconds): 99 HTML templates; 98 ported, 1 not (an `end` that closes an element opened in another block). 14 need only `@variable` arguments; 84 leave Ruby to the caller in 303 places (44 partials, 37 loops, 26 `team_accent_text`, 25 `link_to`, 21 `email_greeting`, ...), plus 61 Ruby statements noted. All 98 files and their translations in 10 languages load together with the framework and pass `pure test`: 931 tests, 0 failed. The generated files are not in this repository (Crux's templates are Crux's); the tool is.

## Limits

- Open and click tracking are Postmark's (`TrackOpens`); a report of opens is the `open` event in an app's handler, as Crux's funnel does.
- Attachments and inline images are not built.
- `email.rich` does not nest elements, and a `<b>` in a key that is not an `_html` key is bold rather than escaped text.
