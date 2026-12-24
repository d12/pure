# File uploads and storage

Rails' Active Storage, built the Pure way: large request bodies spooled to disk instead of memory, multipart forms parsed without copying, files kept in S3 with their metadata in the database, the copy to S3 made by a background job, and downloads through signed, expiring links. The language provides blobs, spooling and presigned URLs; the framework builds storage on them (`docs/architecture.md`).

| Layer | File | What |
|---|---|---|
| core | `src/blob.c`, `src/host.c` | blob references and their primitives, spooling a body as it arrives, `body-blob` in contract requests, `presign` |
| lib | `lib/blob.pure` | reference helpers (`blob.size`, `blob.slice`, `blob.all`) |
| lib | `lib/s3.pure` | `s3.put-blob` (a blob as the body) and `s3.head` (exists, and how long) contracts |
| framework | `framework/http.pure` | bodies over 1 MiB are spooled (`http.request`'s `blob`), `100 Continue`, `http.body-ref` |
| framework | `framework/multipart.pure` | `multipart/form-data` over a blob: a file part is a slice, never a copy |
| framework | `framework/storage.pure` | records, upload/verify/purge jobs, direct uploads, access decisions, signed links, serving, attachments, image analysis |
| app | `examples/app/feed.pure` | avatars (public), private files, direct uploads |

## Blobs: big bytes outside the arena and the database

A blob is a byte string kept as a file named by its SHA-256, in the blob directory (`pure serve --blobs DIR`, default `DIR/blobs` beside `--db`, else `/tmp/pure-blobs`). Under `pure test` and `pure run` blobs live in memory, emptied before each test. A program never holds the bytes; it holds a **reference**: 48 bytes, the content hash then be64 offset and be64 length of a slice.

```
(blob-read ref off n)     bytes [off, off+n) of the slice, clipped to it; "" for a reference to nothing
(blob-find ref pat from)  first index >= from of pat inside the slice, else -1 (memmem in the runtime)
(blob-of b)               the reference to b; under pure serve the file is written and made durable first
```

The bytes behind a hash never change, so each primitive is a pure function of its arguments, and a test that makes its blobs with `blob-of` runs exactly the code production runs. `blob.slice` (in Pure) narrows a reference without touching the bytes, which is how a multipart file part becomes a reference to part of the request body. The primitives are outside the SMT fragment, like `blake3`.

A reference is a capability: a program uses the references the host gave it or `blob-of` made, never one a client sent, since knowing a hash would be enough to read the blob. Files live `--blob-ttl` seconds (default 7 days) after their last write; anything that must outlive that is copied elsewhere (storage uploads to S3 within seconds).

## Streaming request bodies

The framer can tell the host that a message's body is too big to buffer. The framing result gets an optional field `(spool int)`: when `len > 0` and `spool > 0`, the first `len` bytes are the message's head and the next `spool` bytes its body. The host sends the framer's `out` first (an interim reply: `HTTP/1.1 100 Continue` for a client that asked), then writes the body to a temporary file as it arrives, hashing with SHA-256 as it goes, makes the file durable under its hash, and calls the entry with `in` = the head and the input field `(blob bytes)` = the body's reference. The body is never in memory whole; pipelined bytes after it stay buffered for the next message. A connection that closes mid-body leaves no file behind. `--max-spool BYTES` (default 4 GiB) caps it.

The hook is protocol-neutral: the host spools what the framer says, whatever the protocol. In `framework/http.pure`, `http.framer` spools any body over `http.inline-max` (1 MiB) up to `http.max-spool` (4 GiB, then 413); smaller bodies stay in `body`. `http.body-ref` is the body as a blob either way (`blob-of` of an in-memory body), and `http.body-size` its length.

Measured on the sandbox Xeon, loopback, one worker (`curl --data-binary @200MB`): a 200 MB body arrives, is hashed and is made durable in 2.1 s, and the server's peak RSS is 4.9 MB. The hash the handler sees matches `sha256sum`.

## Multipart forms

`framework/multipart.pure` reads `multipart/form-data` (RFC 7578) through a reference. `(multipart.get body ctype "avatar")` scans part by part with `blob-find` (each delimiter is one memmem), reads only part headers into the arena (at most 16 KiB each, at most 256 parts), and answers a `multipart.part` whose `data` is a slice of the body's blob. So a 1 GB file field costs one pass of memmem and no copy. `multipart.text` reads a text field, up to a limit. Parameter matching only at a parameter's start, so `name=` never matches inside `filename=`.

## Storage

`framework/storage.pure` keeps one record per file under `~as/ID`: owner, created, size, state, public, width, height, S3 key, filename, content type, the local blob reference while it is local, and the S3 ETag.

**Create.** `(storage.create d now entropy upload)` records a file whose bytes the app holds as a reference (a multipart part, a whole body). The content type is **sniffed from the bytes** (PNG, JPEG, GIF, WebP, PDF), never taken from the client; for images, width and height are read from the header (PNG IHDR, GIF, JPEG SOFn, WebP VP8X). The S3 key is `blobs/` + 128 random bits from the request's entropy. The upload job is enqueued in the same transaction, so the job exists if and only if the record does.

**Upload job.** An app's `--tick` entry runs storage jobs with `storage.start`, which answers a `storage.go`: the contract call to make (`put`, `head`, `del`) or nothing. `put` is `s3.put-blob`: the runtime sends the bytes behind the reference (the `body-blob` field of a contract request), so the file is never a Pure value. `storage.after-put` marks the record stored and drops the local reference; every failure is retried with backoff (PUT is idempotent), up to 10 attempts, then the job goes to the dead set. If the file was purged while its upload was in flight, the object is deleted again. The job lease (`storage.lease`, 11 minutes) outlasts the longest call the runtime allows, so a live upload never loses it.

**Direct uploads.** `storage.direct-create` records a file of a declared size without its bytes; the owner gets `storage.upload-url`, a presigned S3 PUT good for 15 minutes, uploads straight to S3, then calls the app, which runs `storage.confirm`. That enqueues a verify job: `s3.head` checks the object's size. The same size marks it stored; another size purges it; a missing object is looked for three times. `storage-direct-readable` (a summary) proves that the owner may read a direct upload as soon as it is recorded, so an app that decides access right after `direct-create` never sees a deny there (the feed's `direct-upload` has no 500).

**Read.** `(storage.decide d viewer id)` is the only way to read a file: `allow` for a public file, or a private one whose owner (a viewer >= 0) asks; `deny 404` otherwise, including for a file that does not exist, so ids leak nothing. `allow` carries a sealed `storage.grant`, and links and upload URLs are made only from a grant (`storage.link`, `storage.path`, `storage.upload-url`), so no code can link to a file it was not allowed to read.

**Links.** `/blobs/ID/UNTIL/SIG`, with `SIG` = the first 16 bytes of `(mac "storage" "blob ID UNTIL")` in hex (`pure serve --key storage=FILE`). A link is a bearer capability until `UNTIL`. `storage.serve` checks it in constant time and answers: for a stored file, 303 to a presigned S3 GET good for 5 minutes, with `response-content-type` and `response-content-disposition` signed in, so S3 serves the same headers; for a file still local, the bytes (up to 16 MiB). Images the analyzer recognised are served inline with their type. Everything else is an attachment, as `application/octet-stream`. Every answer has `x-content-type-options: nosniff` and `content-security-policy: default-src 'none'; sandbox`, so an uploaded HTML or SVG file cannot run script in the app's origin.

**Attachments.** `(storage.attach d record-key "avatar" id now)` is `has_one_attached`: it replaces the attached file and purges the old one. `storage.detach`, `storage.attached`. **Purge** deletes the record now and the S3 object by a job.

## Presigned URLs

`(presign name target now)` is a SigV4 query-string URL for the endpoint `name` (`--endpoint s3=https://BUCKET.s3.REGION.amazonaws.com --sign s3=aws4:REGION:s3`). `target` is `"METHOD /path?query"` (encoded as on the wire); `X-Amz-Expires` defaults to 900 and may be set in the query, as may `response-content-*`. `now` is the signing time, an input the program got from the host, so the URL is a pure function of its arguments and a key no value holds, as with `mac`. Under `pure test` the URL names `NAME.test` and is signed with a fixed public key. Lines after the query, `"\ncontent-length: 1000\ncontent-type: application/pdf"`, are headers the request must send exactly (lower case, sorting before `host`, at most four): an upload URL made that way takes one file of that size and type. The signature was checked against an independent SigV4 implementation (Python `hmac`/`hashlib`, same canonical request) and is byte-identical.

## Proofs and tests

| Claim | Result |
|---|---|
| `storage-private-owner-only`: `decide` allows a private file to its owner only, for every database | proved, 3 ms |
| `storage-missing-denied`: a file that does not exist is never allowed | proved, 2 ms |
| `storage-lost-lease-noop`: an upload outcome recorded after the lease was lost changes no key | proved for every length, 14 s (own solver with the Z3 fallback for one invariant step; it was bounded, and needed `ulimit -s unlimited` before the bit-blaster became iterative) |
| `blob-slice-within`: a slice is never longer than its reference | proved, 89 ms |
| `app-files-private` (feed app): the same, through the app's types | proved, 3 ms |
| `app-only-gets-are-public` (feed app, whole router, with the new routes) | still proved, 0.58 s (a summary of `classify`) |

Tests: `lib/blob.pure` (6), `framework/multipart.pure` (7), `framework/storage.pure` (16: analysis, upload job, retries, purge during upload, decide, links, expiry and tampering, local serving, attachments, direct uploads), `lib/s3.pure` (head and put-blob), `framework/http.pure` (spool framing, 100 Continue, 413), and 9 request tests in the feed app (avatar upload and link following, non-images refused, owner-only files, HTML served as an attachment, the upload job to S3, direct uploads).

Live, against a stand-in S3 over HTTP: signup, a multipart avatar, and a 5 MB file (spooled, parsed through the blob) were stored; the stand-in received both with the right SHA-256 and a SigV4 `authorization`; the avatar link and the file link redirected to presigned URLs; another user's token got 401/404.

## Not done

- **Large objects to S3 in parts.** `s3.put-blob` reads the slice into memory for the PUT (the transport builds the request in one buffer). Spooling in is streamed; sending out is not. Next: S3 multipart upload (create, upload-part per 16-64 MiB slice, complete) as contracts, which also lifts S3's 5 GB single-PUT limit.
- **Variants** (thumbnails, resizing). Needs an image decoder and encoder; analysis reads only headers.
- **Mirrors and other services** (GCS, Azure, local disk as a service). The S3 contract is the only service.
- **Checksums from the client** (Content-MD5 on direct uploads): the size is checked, not the bytes.
- **Purging unattached files** on a schedule (Rails' `purge_unattached`).
