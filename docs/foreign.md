# Vetted crypto behind a foreign boundary

All of Pure's cryptography and TLS used to be written in-tree: SHA-2, HMAC, HKDF, AES-GCM, X25519, P-256 and
P-384, RSA, the TLS 1.3 client, and everything built on them (`mac`, encrypted fields, `sign`/`sig-verify`, SigV4,
OAuth and service-account tokens, JWT verification). It passed published vectors, but nobody outside reviewed it,
and none is coming. So the runtime now calls a vetted C library for every primitive, and the in-tree code stays
on as an oracle. The library is foreign code, and Pure does not trust it any more than a remote service: proofs
treat each call as an unknown function bounded by a declared contract, and the runtime checks that contract on
every call. This is the same stance `docs/effects.md` takes towards outgoing network calls.

## Which library

| Library | Covers what Pure uses? | Assurance | Notes |
|---|---|---|---|
| **AWS-LC** (chosen) | Yes: SHA-2, HMAC, HKDF, AES-GCM, X25519, P-256/P-384 ECDSA and ECDH, RSA, TLS 1.3 + X.509 | BoringSSL lineage (Chrome, Android); FIPS 140-3 validated; s2n-bignum's HOL Light proofs cover P-256, P-384, X25519 and RSA arithmetic **on ARM64 and x86-64**; SAW proofs cover SHA-2, HMAC, HKDF and AES-GCM | AWS's own library, tuned for Graviton. Apache-2.0 OR ISC (BoringSSL/OpenSSL parts ISC/Apache) |
| BoringSSL | Yes | Same lineage, less formal verification | No stable releases or versioning, by policy |
| HACL\* / EverCrypt | Primitives only: no TLS, X.509 or P-384 | Formally verified (F\*): functional correctness, memory safety, secret independence | The best fit for Pure's ethos, but TLS would still need another library |
| mbedTLS | Yes, TLS 1.3 included | Widely deployed, reviewed | A history of timing issues; no verification |
| BearSSL | No TLS 1.3 | Careful constant-time design | Unmaintained since 2018 |
| libsodium, Monocypher | No P-256, RSA or AES-GCM | Excellent for what they cover | Would not let us drop the in-tree code |

AWS-LC is the only candidate that replaces everything at once, TLS included. It is verified exactly where
our risk was highest (bignum and elliptic-curve arithmetic on the production CPU) and is maintained by the
operator of our production hardware.

## Build

`tools/aws-lc.sh TARGET OUT` fetches the Go-module zip of the pinned release (AWS-LC 1.73.0) from
proxy.golang.org. Those bytes are recorded in Go's checksum transparency log, and the script also checks them
against a SHA-256 pinned in the script. It then builds `libcrypto.a` and `libssl.a` with cmake into
`build/aws-lc/TARGET` and links them statically. Nothing is vendored into the repository. `AWSLC_ZIP=FILE`
uses a copy already on disk.

- Needs **cmake** (and ninja or make), plus a C/C++ compiler. On the Mac: `brew install cmake`. Neither Go nor
  Perl is needed, because the pregenerated assembly is used.
- Build time: about 25 to 35 s once (sandbox Xeon, 4 cores). After that the library is just two archives on
  the link line, and the edit loop is untouched.
- The **CPU-jitter entropy source is disabled** (`DISABLE_CPU_JITTER_ENTROPY`). Randomness comes from the OS
  (getrandom/getentropy), as it always did in Pure's `rand_bytes`. With jitter enabled, the first random draw
  cost 23 ms per process, and the macOS cross build needs CoreServices.
- Targets: `make` (host), `make arm64` (static, aarch64-linux-gnu, run under qemu), `make macos` (zig). zig's
  Mach-O linker crashes on AWS-LC's assembly objects, so the cross build uses the C fallbacks
  (`OPENSSL_NO_ASM`). It is a compile-and-link check only; a native build on the Mac (`make` with Apple clang)
  uses the assembly.
- `-DPURE_OWN_CRYPTO` builds without the library, mapping every name to the in-tree code. `make verify` (CBMC)
  and the fuzzer use it.
- The native executables of `pure build` are unchanged: they contain no C primitives, so they never link the
  library.

Size (stripped):

| Build | Before | With AWS-LC |
|---|---|---|
| x86-64, dynamic libc | 724 KB | 3.83 MB |
| ARM64 static | 1.60 MB | 3.63 MB |

The AVX-512 AES-GCM code alone is 700 KB on x86-64. `-ffunction-sections` plus `--gc-sections`
(`-dead_strip` on macOS) already removes what is unreferenced.

## The boundary (`src/foreign.c`, `src/foreign_tls.c`)

The functions the rest of the runtime calls (`sha256*`, `hash_n`, `hmac256`, `md_hash`, `hmac_md`, `hkdf_n`, `gcm_*`, `ecdsa_verify`,
`rsa_pkcs1_verify`, `p256_pub`, `p256_ecdh`, `p256_sign`, `rsa_sign256`, and `tls_*`) are defined in
`src/foreign.c` and `src/foreign_tls.c`. The in-tree versions in `src/crypto.c` and `src/tls.c` are renamed
`own_*`. `PURE_CRYPTO` chooses the mode at run time:

- `vetted` (default): AWS-LC.
- `own`: the in-tree code only (the old behaviour, including src/tls.c's TLS engine).
- `check`: both. Every deterministic result is compared and the process aborts on a difference. ES256 under
  `pure serve` is randomized, so there the oracle verifies the library's signature instead.

Each wrapper checks what the library hands back before Pure sees it. A failure stops the process with
`pure: foreign F broke its contract: ...`:

| Primitive | Contract (what proofs may assume) | Checked at run time by |
|---|---|---|
| `hmac-sha256`, `sha256`, `mac`, `blake3` | 32 bytes | the wrapper (HMAC length) |
| `md5`, `hmac-md5` / `sha1`, `hmac-sha1` | 16 / 20 bytes | the wrapper (HMAC length) |
| `sha256-more` / `sha256-end` | a running SHA-256: 40 to 103 bytes (the state words, the byte count, then the count mod 64 bytes not yet compressed) / 32 bytes; `""` or any malformed state starts afresh | the state is loaded into AWS-LC's `SHA256_CTX` and saved back from it; a byte count that disagrees with its pending bytes breaks the contract, and check mode compares the whole state with the in-tree context after every update |
| `scrypt` | 32 bytes when the cost is in range (`scrypt_ok`), else `""` | the range is checked before the call; the library refusing an in-range cost breaks the contract (`docs/passwords.md`) |
| `sign` | 64 bytes; `(sig-verify (++ "E" (public-key n)) m (sign n m)) = 1` | p256_sign verifies every signature it makes under the key's public key |
| `public-key`, `p256-public` | 65 bytes starting 04 (`p256-public`: or "" unless a 32-byte scalar) | the wrapper (point encoding) |
| `sig-verify` | 0 or 1 | by construction |
| `p256-ecdh` | "" or 32 bytes, "" unless the scalar is 32 bytes | the wrapper |
| `aes128gcm` | len m + 16 with a 16-byte key and 12-byte nonce, else "" | the wrapper (AEAD output length) |
| `gcm-seal` | len m + 16 with a 12-byte nonce, else "" | the wrapper (AEAD output length) |
| `gcm-open` | "" or len c − 15, first byte 01 | by construction |
| `encrypt` | len p + 33, first byte 01; `(decrypt n x (encrypt n x p)) = 01 ++ p` | enc_prim opens everything it seals |
| `decrypt` | "" or len c − 32, first byte 01 or 02 | by construction |
| `decrypt-hkdf384` | "" or len c − 27, first byte 01 | by construction |
| `encrypt-hkdf384` | len m + 28 for an info of at most 256 bytes, else "" | by construction |

The prover side is `fx_smt_call` in `src/db.c`. Each primitive is an uninterpreted function of its arguments,
and its value is made canonical to exactly what the contract allows: a length, a leading byte, or a 0/1 result.
Nothing else is assumed: `examples/foreign.pure` refutes `wrong-hmac-is-zero`, because the library could return
any 32 bytes.

The two laws are encoded where they apply. For `sig-verify`, the signature argument must be a `sign` application,
found through `let` bindings; then the key and message are compared by value. For `decrypt`, the ciphertext must
be an `encrypt` application. Matching follows lets only within the frame being encoded: a callee's definition,
or a callee inlined into a claim, starts a new frame (`fx_gen`), so a local of one body is never read as
another's.

`examples/foreign.pure` proves every contract and both laws (`own-signature-verifies`, `decrypt-undoes-encrypt`)
and refutes the claims the laws do not support (`wrong-decrypt-other-context`).

Limits:

- The laws match the signature or ciphertext by form. A signature passed in through a function parameter, or
  rebuilt by other code, is just an unknown value.
- `wrong-*` claims about `sig-verify` over free byte arguments come back `unknown` rather than `REFUTED` (both
  the own solver and Z3). This is the known weakness with uninterpreted functions over arrays in
  `docs/effects.md`, not something the contract adds.

Found along the way: the solver query cache (#122) answered a recorded *retry* as `unknown` straight away. That
skipped the escalation that follows a retry (wider closure rounds, then the Z3 fallback), so a `wrong-*` claim
refuted on the first run came back `unknown` on the next. Recorded retries are now tried again, as unknowns
always were. Cached unsat and sat answers are unchanged.

## Determinism

Tests must be pure functions of the code they run, and signing with a random nonce would break that. So outside
`pure serve` (where keys are test keys derived from public names), ES256 uses RFC 6979's deterministic nonce:
`fx_rfc6979`, over the library's HMAC, passed to AWS-LC's
`ECDSA_sign_with_nonce_and_leak_private_key_for_testing`. Under `pure serve` with real keys, `fx_hedged` is set
and signing uses AWS-LC's hedged ECDSA (random nonce mixed with key and message), which resists fault and RNG
attacks. RS256 (PKCS#1 v1.5) is deterministic everywhere. `PURE_CRYPTO=check` confirms that the library's RFC
6979 signatures equal the in-tree ones byte for byte.

## TLS

`src/foreign_tls.c` serves the same sans-I/O interface `src/client.c` drives, over AWS-LC's libssl with two
memory BIOs. Compared with the in-tree client:

- **Versions:** TLS 1.3, or TLS 1.2 with ECDHE and an AEAD only (no CBC, no RSA key exchange). The in-tree client
  was 1.3-only. 1.2 is there for webhook targets and older APIs, and TLS 1.3's downgrade sentinel still applies.
- **Key exchange:** X25519MLKEM768, a post-quantum hybrid, is offered first (AWS-LC's default groups), then
  X25519 and P-256.
- **Certificates:** checked by the library's X.509 verifier against the same PEM trust store. Host names are
  checked with no partial wildcards, and IP literals against IP SANs. Error strings are kept for the cases
  `tests/tls-interop.sh` checks.
- **Unchanged:** SNI, ALPN http/1.1, no client certificates.

Handshakes against local OpenSSL servers take 1.8 to 4.1 ms, against 2.0 to 6.3 ms for the in-tree client.

The database's own connections (`docs/db-server.md`, Security) use the same library on file descriptors directly
(`dbtls_*` at the end of `src/foreign_tls.c`): the only place Pure is a TLS *server*. TLS 1.3 only, no tickets,
the same chain and name checks. A build with `-DPURE_OWN_CRYPTO` refuses the TLS flags rather than falling back
to the in-tree client, which has no server side.

## What stays in-tree, and why

- **BLAKE3** (`src/blake3.c`): the content hash behind Merkle hashing, the code cache and `blake3`. AWS-LC has no
  BLAKE3. It is checked against the official vectors. If BLAKE3 is ever used for authentication, the official
  C implementation (CC0/Apache-2.0) can be wrapped the same way.
- **Key parsing** (`pkey_parse`: PEM, PKCS#8, SEC1, PKCS#1): it reads files the operator supplies, not peer input.
- **`p256_scalar_ok`**: a range comparison.
- **SigV4, OAuth and JWT logic**: protocol code, now running over the vetted HMAC, SHA-2, ECDSA and RSA.
- **Randomness**: `rand_bytes` is `getentropy`, the kernel CSPRNG.

## Checking it

- `make tls-check`: the published vectors (FIPS 180, RFC 4231, RFC 5869, the GCM spec, RFC 7748, RFC 6979, NIST
  CAVS, RFC 8291), run three times (vetted, own and check), then TLS interop against OpenSSL servers.
- `make foreign-check`: Wycheproof (C2SP, pinned and hash-checked like the library). 3,616 vectors across
  AES-GCM, HMAC-SHA256, HKDF-SHA256/384, ECDSA P-256/P-384 (P1363), ECDH P-256, and RSA PKCS#1 v1.5 (2048, 3072
  and 4096 bits with SHA-256/384/512). Each runs on AWS-LC and on the in-tree code. Today **both pass every
  vector**. The in-tree code had been tested against vectors before, but never against Wycheproof's edge cases.
- `examples/foreign.pure` (tests and proofs). In this change, every crypto-using library and example passes its
  tests under all three modes (`PURE_CACHE=off` so recorded results are not reused), as do
  `tests/billing.sh`, `tests/push.sh` and `tests/services.sh` over the new TLS.

Measurements (sandbox Xeon, x86-64, `build/tls-check`):

| | AWS-LC | in-tree |
|---|---|---|
| ES256 sign | 79 µs (including the verify the contract requires) | 264 µs (without one) |
| P-256 ECDH | 39 µs | 252 µs |
| RS256 sign, 2048-bit | 2.1 ms | 23 ms |
| AES-128-GCM | 11.8 GB/s | 0.6 GB/s |

The library is constant time where the in-tree code was weakest. The in-tree RSA ladder and the variable-time
public-key verification ran on secrets, or close to them, and AWS-LC's RSA signing uses blinding.

## Licensing

AWS-LC is Apache-2.0 OR ISC for its own code, with ISC (BoringSSL), Apache-2.0 and OpenSSL/SSLeay-derived
notices for inherited files, all permissive. A distributed `pure` binary must carry AWS-LC's `LICENSE` text.
It is at `build/aws-lc-VERSION/src/LICENSE` after a build, and `deploy/install.sh` installs it as
`/usr/local/share/doc/pure/AWS-LC-LICENSE`.

## Next

- Run `make && sh tests/macos-smoke.sh` on the M2 with cmake installed. This is the first native macOS build of
  the library (the cross build cannot run here).
- Measure on Graviton: the s2n-bignum and AES/PMULL paths are the ones AWS tunes for Neoverse.
- Wrap the official BLAKE3 if it ever carries authentication.
- Turn the by-form laws into lemmas over the call graph, so a signature passed through a parameter still
  verifies.
