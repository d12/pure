# Encrypted fields

Status: built. The `encrypt`/`decrypt` primitives (`src/db.c`, AES-256-GCM in `src/crypto.c`), the `(encrypted KEY f...)` clause of typed tables (`src/table.c`), key rotation, and `examples/encrypted.pure`. Reading data a Rails app encrypted with Lockbox is `docs/import.md`.

Crux encrypts a few columns at rest with Lockbox: each athlete's medical and emergency info (one JSON payload, padded to 4 KB so its length says nothing), Patreon and ads OAuth tokens, and users' OAuth tokens. Nothing readable is in the database, its backups or its dumps. Pure gives the same guarantee with one clause in the table and a key the runtime holds.

## Primitives

```
(encrypt name ctx plain)   -> 01 kid(4) nonce(12) ciphertext tag(16)       33 bytes over the plaintext
(decrypt name ctx value)   -> 01 plain | 02 plain | ""                     current key, an older key, does not open
```

- **The key never becomes a value.** `name` names a key the runtime holds, exactly like `mac`'s (`docs/web.md`): `pure serve --key NAME=FILE` (and `pure migrate`, `pure load`) load it, no primitive returns it, and a program asking for a name with no key traps. Under `pure test`, `run` and `prove` the key is a fixed public one derived from the name (`sha256("pure test key " ++ name)`), so tests stay pure functions of the code and a production key is never needed, or usable, outside the server. Subkeys for encryption, the nonce and the key id are HMAC-SHA256 of the key file's key under fixed labels.
- **AES-256-GCM with a synthetic nonce.** The nonce is the first 12 bytes of HMAC(nonce key, be64(len ctx) ctx plain), the associated data is `01 kid ctx`. The function is deterministic: no entropy is threaded through a save, a test of a save is reproducible, and a nonce repeats only where `(ctx, plain)` repeats, which then gives the same ciphertext (it reveals only that equality). With a constant `ctx` this is deterministic encryption, usable as a lookup key (Lockbox's blind indexes serve the same need; Crux has none).
- **Bound to a context.** A value only decrypts under the `ctx` it was made with. Tables use `prefix 0 field 0 pk`, so a ciphertext copied to another row, column or table does not open (`medical-bound-to-row`).
- **Total.** `decrypt` answers `""` for anything that does not open: a wrong key, a wrong ctx, a truncated or altered value. In proofs both are uninterpreted functions of their inputs, like `mac`.
- The format is checked against an independent implementation (Python's `cryptography`, `encrypt-vector`) and gives the same bytes on x86-64 and ARM64 (qemu).

## In tables

```
(table medical "med" (id int) (team int) (athlete int) (payload bytes) (role bytes)
  (key id) (unique by-athlete athlete) (index by-team team) (encrypted "medical" payload))
```

`(encrypted KEY f...)` names `bytes` fields stored encrypted under the runtime's key `KEY` (several clauses, up to 4 keys per table). The row value holds `encrypt KEY (prefix 0 f 0 pk) value` in the field's place; `T.get` and every read decrypt; the record a handler sees holds the plaintext, so checks, templates and JSON work unchanged. Generated as well:

| Definition | Meaning |
|---|---|
| `(T.seal.f r)`, `(T.open.f pk... c)`, `(T.age.f pk... c)` | one field's value encrypted, opened ("" if it does not), and its key age |
| `(T.key-age pk... v)`, `(T.age-at d k)` | a row's: 0 if a field does not open, 2 if one opened under an older key, 1 otherwise |
| `(T.stale d pk...)` | the row was written under an older key |
| `(T.reencrypt d pk...)` | the row written again under the current key (only the row changes: no index holds an encrypted field) |

- An encrypted field cannot be in an index, a search index or a rollup: their keys would hold the plaintext. The layout hash includes which fields are encrypted under which key name, so encrypting an existing field is a migration.
- `T.valid` (hence `pure migrate --check` and the end of `pure load`) requires every encrypted field of every row to open under a key held for it: started with the wrong key file, the check fails before anything is served.
- Claims: save, delete and index claims prove as before. A field's codec round trip is decrypt after encrypt, which the solver sees as two unrelated functions, so encrypted fields have no `codec-` claim; tests carry it.
- Padding to hide lengths (Crux pads medical info to 4 KB) is the application's: pad the JSON before saving.

## Key rotation

Give the new key after the old one, `--key medical=OLD --key medical=NEW`: the last key given for a name is current. Reads open values under either key; saves write under the new one; `T.stale` finds rows still under the old one and `T.reencrypt` rewrites them, a job can sweep a table in batches. Once no row is stale, drop the old key. Checked in the sandbox against a durable database: rows under key A read under `A, B` with `stale` 1, after the sweep read under `B` alone, and `pure migrate --check` with only `A` refuses the table.

## Cost

Sandbox Xeon, `pure load` of 100k rows each holding two Lockbox columns (decrypt with HKDF-SHA384 per value, then `encrypt` per field): 2.8 s, about 28 µs a row against 4.6 µs for a row of two ints. Most of it is Lockbox's key derivation at load; `encrypt`/`decrypt` themselves are two HMACs and one AES-GCM pass.
