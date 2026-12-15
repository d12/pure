# bookings (Python, stdlib only)

- `run` starts `server.py` (ThreadingHTTPServer). No `build` step is needed.
- All state lives in memory; every mutating request appends one JSON line (all its changes) to
  `$DATA_DIR/journal.jsonl` and fsyncs before the response is sent. Startup replays the journal and
  drops a torn last line. A single global lock serialises request handling (BKG-20).

Choices where the spec is silent:
- `POST /users` ignores members other than `name`.
- Integers in JSON (`room_id`) must be JSON integers (not `1.0`, not booleans). `null` for any member is invalid.
- PATCH /bookings: giving `start` or `end` at all counts as "changing" them for the invalid_state rule;
  waitlist promotion runs only when the slot value actually changed.
- Cancelling a waitlisted booking is allowed even if it is in the past.
- `GET /bookings?room_id=` accepts any decimal integer; an unknown room gives an empty list.
- `If-Match` accepts `N` or `"N"` exactly (surrounding whitespace ignored).
- Cursor is `START_EPOCH.ID` of the last item returned; the next page holds items sorted after it.
- Idempotency bodies are compared as canonical JSON (sorted keys) when they parse, else as bytes.
- A non-`HEAD` method on a known path that is not listed gets 405; HEAD sends no body.
