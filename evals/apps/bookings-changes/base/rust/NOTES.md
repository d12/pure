# bookings (Rust)

Build: `./build` (cargo release build). Run: `PORT=... DATA_DIR=... ADMIN_TOKEN=... ./run`.
Smoke test: `python3 tests/smoke.py` (starts its own server on port 18765).

Design: one std-only HTTP/1.1 server (thread per connection, keep-alive), all state in memory
behind one mutex, so requests are serialised (BKG-20). Every write appends one JSON line
(an array of full records) to `DATA_DIR/log.jsonl` and fsyncs before the response is sent
(BKG-19/21). On start the log is replayed; a torn last line is truncated.

Choices where the spec is silent:
- `POST /users` ignores members other than `name`.
- A PATCH booking "changes start/end" when `start` or `end` is present in the body (even with the
  same value); promotion runs only when the slot actually changed.
- Cancelling a waitlisted booking is allowed at any time; it does not trigger promotion.
- `room_id` that names no room in `POST /bookings` is `validation` on `room_id`.
- `GET /bookings?room_id=` must be a positive integer; an unknown room gives an empty list.
- Cursor is `START_ID` (opaque to clients); a malformed one is `validation` on `cursor`.
- `If-Match` that is not a plain/quoted decimal equal to the version (e.g. `*`, `W/"1"`) fails with 412.
- An `Idempotency-Key` outside 1-64 printable ASCII is ignored. `idempotency_mismatch` responses are not stored.
- Query values are percent-decoded (`+` as space).
- Bodies over 1 MiB are answered (413 or an earlier fault) and the connection is closed.
