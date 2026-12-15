# bookings (Pure)

- `bookings.pure`: the whole service (tables, validation, handlers, router). `run` starts
  `pure serve ... main --frame frame --db $DATA_DIR/db --workers 1`. No build step: the server compiles at start (~25 ms).
- State: the Pure database in `$DATA_DIR/db` (fdatasync before every reply, so SIGKILL-safe); the
  code cache in `$DATA_DIR/.pure-cache`; `$DATA_DIR/admin.conf` holds the hex of `ADMIN_TOKEN`
  (passed as a `--config` record; the token is compared as hex so any bytes survive the config format).
- Concurrency: every request is one database transaction; the host serialises commits (one worker).
- Tests: `python3 test.py` (smoke tests incl. restart, SIGKILL, 20 concurrent creates); `python3 perf.py` (2,000 bookings).

Choices where the spec is silent:
- `title`/`waitlist` given as `null` is a validation error (only absence gives the default).
- PATCH "changing start or end" means the member is present, even with the same value.
- List: `room_id` must be a positive integer without leading zeros (`0` is invalid); `limit` likewise 1-100.
  The cursor is `"START.ID"` of the last item returned; an unparsable cursor is `validation` on `cursor`.
- `tz` is returned in canonical form (`-00:00` comes back as `+00:00`).
- Tokens are 32 characters from `[A-Za-z0-9_-]`, made from the host's 32 random bytes per request.
- A booking only fits when its whole interval lies within the opening window of the local date of its start.
- Malformed HTTP (framer level) gets a JSON 400 `bad_json`; bodies over 16 MB a JSON 413 from the framer.
