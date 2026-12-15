# bookings: a room booking service

Spec format: OpenSpec style. Each requirement has an id (`BKG-n`), a statement using SHALL, and scenarios. The scenarios are examples; the evaluation checks the requirements with its own cases, so implement the statements, not only the examples.

## Delivery

- Your working directory (the submission root) SHALL contain an executable file named `run` that starts the server in the foreground. The evaluation starts it as `/path/to/submission/run` from an unrelated working directory with three environment variables: `PORT` (listen on `127.0.0.1:PORT`), `DATA_DIR` (an existing, empty-at-first directory where all state SHALL be kept; nothing else may be written outside it except temporary files) and `ADMIN_TOKEN` (see BKG-2).
- If the program needs compiling, the root SHALL contain an executable `build` that compiles it. It is run once, from the submission root, before any test, with a 10 minute limit.
- The server SHALL accept requests within 15 seconds of starting. It is stopped with SIGTERM (and SIGKILL in BKG-21) and started again on the same `DATA_DIR`.
- HTTP/1.1 with `Content-Length` request bodies (no chunked uploads); keep-alive optional. Every response with a body SHALL have `Content-Type: application/json` and a body that is a JSON object.
- Use only the standard library and packages of your language's normal package manager; no external database server. Each request is answered within 2 seconds with up to 2,000 bookings stored.

## Conventions

### Requirement: BKG-1 Times and the clock
A timestamp SHALL be a string `YYYY-MM-DDTHH:MM:SSZ` in UTC naming a real date and time (hours 00-23, minutes and seconds 00-59). Every timestamp the server prints uses exactly this form. A local time of day is `HH:MM` (00:00 to 23:59, plus `24:00` where allowed). The current time ("now") SHALL be the value of the request's `X-Now` header when it holds a valid timestamp, otherwise the system clock.

### Requirement: BKG-2 Users and authentication
`POST /users` with `{"name": NAME}` (needs no authentication) SHALL create a user and return 201 with `{"id": ID, "name": NAME, "token": TOKEN}`: ids are 1, 2, 3, ... in creation order; NAME is trimmed of leading and trailing whitespace (space, tab, `\n`, `\r`) and has 1 to 50 code points; other members are ignored; TOKEN is a string of at least 16 characters from `[A-Za-z0-9_-]`, unique, that the server never shows again. Every other request SHALL carry `Authorization: Bearer TOKEN` naming a user, or `Bearer` followed by the `ADMIN_TOKEN` value, which makes the request an admin request. `GET /me` SHALL return 200 with `{"id": ID, "name": NAME}` for a user and `{"id": 0, "name": "admin"}` for the admin.

### Requirement: BKG-3 Errors
Every error response SHALL have the body `{"error": {"code": CODE, "message": TEXT}}`, plus `"field": NAME` inside `error` for `validation`. TEXT is any non-empty string. Codes and statuses: `bad_json` 400 (body is not a JSON object, or not valid UTF-8 JSON), `unauthorized` 401, `forbidden` 403, `not_found` 404, `method_not_allowed` 405, `conflict` 409, `quota_exceeded` 409, `invalid_state` 409, `precondition_failed` 412, `too_large` 413 (request body over 65,536 bytes), `validation` 422, `slot_invalid` 422, `idempotency_mismatch` 422.

### Requirement: BKG-4 Check order
When a request has several faults, the server SHALL report the first in this order: (1) `not_found` for an unknown path, `method_not_allowed` for a known path with another method; (2) `too_large`; (3) `unauthorized` (missing header, not `Bearer `, unknown token); (4) `forbidden` (a user on an admin-only endpoint); (5) `not_found` for the room or booking named in the path; (6) `precondition_failed`; (7) `bad_json`; (8) `validation`, in the member order the endpoint lists; (9) the endpoint's own rules in the order it lists them.

### Requirement: BKG-5 Routing
The known paths and methods SHALL be: `/users` POST; `/me` GET; `/rooms` GET, POST; `/rooms/ID` GET, PATCH; `/rooms/ID/availability` GET; `/bookings` GET, POST; `/bookings/ID` GET, PATCH; `/bookings/ID/cancel` POST. ID is a positive decimal integer without leading zeros; any other segment there (`0`, `01`, `abc`) makes the path unknown. A trailing `/` is a different, unknown path. A query string never changes which path it is. Unknown query parameters are ignored.

## Rooms

### Requirement: BKG-6 Room shape and validation
A room SHALL be returned as `{"id", "name", "tz", "open", "close", "days"}`. Members, validated in this order, first failure reported as `validation` with its name:
- `name`: a string, trimmed as in BKG-2, 1 to 50 code points.
- `tz`: the room's fixed UTC offset, `+HH:MM` or `-HH:MM`, from `-12:00` to `+14:00`, minutes 00, 15, 30 or 45.
- `open`, `close`: local times of day, minutes a multiple of 15; `open` is `00:00` to `23:45`, `close` is `00:15` to `24:00`; `open` SHALL be before `close` (if not, the error is on `close`).
- `days`: a non-empty array of weekday names from `mon tue wed thu fri sat sun` without duplicates; stored and returned in that weekday order.
Any other member fails, reported after these in bytewise order of name. Ids are 1, 2, 3, ... in creation order.

### Requirement: BKG-7 Room endpoints
`POST /rooms` (admin only) SHALL create a room from all five members (each required: missing is `validation` on it) and return 201 with the room. `PATCH /rooms/ID` (admin only) SHALL change the members given (validated as above against the merged result, so `open` must stay before `close`) and return 200; existing bookings are not affected. Room names are unique ignoring ASCII case: a create or rename to a name another room holds is `conflict` (after validation). `GET /rooms` SHALL return 200 with `{"items": [ROOM...]}` sorted by id; `GET /rooms/ID` returns the room. Any authenticated request may read rooms.

### Requirement: BKG-8 Opening hours
A booking `[start, end)` SHALL fit a room's hours when, in the room's local time (UTC plus `tz`), start falls on a local date D whose weekday is in `days`, start is at or after D's `open`, and end is at or before D's `close` (`24:00` meaning the next midnight). A booking never spans two local dates' windows.

#### Scenario: offset
- **GIVEN** a room with `tz` `+02:00`, `open` `08:00`, `close` `18:00`, days `["mon"]`
- **THEN** `2025-03-03T06:00:00Z` to `2025-03-03T07:00:00Z` fits (08:00-09:00 local on Monday 3 March), and `2025-03-03T05:45:00Z` to `2025-03-03T06:15:00Z` does not

### Requirement: BKG-9 Availability
`GET /rooms/ID/availability?date=YYYY-MM-DD` SHALL return 200 with `{"date": DATE, "free": [{"start": TS, "end": TS}...]}`: the maximal intervals of the room's opening window on that local date not covered by any confirmed booking, in time order, as UTC timestamps. On a day the room is closed, `free` is `[]`. A missing or invalid `date` is `validation` with field `date`. Now plays no part.

## Bookings

### Requirement: BKG-10 Booking shape
A booking SHALL be returned as `{"id", "room_id", "user_id", "title", "start", "end", "status", "version"}`: `status` is `confirmed`, `waitlisted` or `cancelled`; `version` starts at 1 and every change to a booking (reschedule, title, cancel, promotion) adds 1. Every response whose body is one booking SHALL carry the header `ETag: "VERSION"`. Ids are 1, 2, 3, ... in creation order over all users, never reused.

### Requirement: BKG-11 Create
`POST /bookings` (users only: the admin gets `forbidden`) SHALL take `room_id` (integer naming an existing room), `start`, `end` (timestamps), optional `title` (string of at most 100 code points, default `""`, stored as given) and optional `waitlist` (boolean, default false), validated in that order as `validation`; any other member fails after these in bytewise order of name. Then the rules, in order:
1. `slot_invalid` unless: start and end are on 15-minute boundaries (minutes 00, 15, 30, 45; seconds 00), end is after start, the length is at most 4 hours, start is at or after now, and the slot fits the room's hours (BKG-8).
2. If the slot overlaps a confirmed booking of the same room (half-open intervals: touching is not overlapping): with `waitlist` true the booking is created with status `waitlisted`; otherwise `conflict`.
3. A booking that would be confirmed is `quota_exceeded` if its user already has 3 confirmed bookings whose end is after now.
On success: 201 with the booking and `Location: /bookings/ID`.

### Requirement: BKG-12 Visibility
A user SHALL see only their own bookings: `GET /bookings/ID`, `PATCH` and `cancel` on another user's booking are `not_found`. The admin sees and may change every booking. `GET /bookings/ID` returns 200 with the booking.

### Requirement: BKG-13 Reschedule and rename
`PATCH /bookings/ID` with any of `start`, `end`, `title` (validated as in BKG-11; any other member fails, including `room_id`, `waitlist`, `status`) SHALL change them and return 200 with the booking. Rules, in order: a cancelled booking is `invalid_state`; changing `start` or `end` of a booking that is not confirmed, or whose current start is before now, is `invalid_state`; the new slot is checked as in BKG-11 rule 1 (`slot_invalid`) and must not overlap another confirmed booking of the room (`conflict`). The quota is not checked. A failed PATCH changes nothing. A PATCH that changes no member still adds 1 to `version`.

### Requirement: BKG-14 Cancel
`POST /bookings/ID/cancel` (no body needed; any body is ignored) SHALL set the booking's status to `cancelled` and return 200 with it. Cancelling a cancelled booking, or a confirmed booking whose end is at or before now, is `invalid_state`.

### Requirement: BKG-15 Conditional changes
`PATCH /bookings/ID` and `POST /bookings/ID/cancel` with an `If-Match` header SHALL proceed only if its value is the booking's current version as a decimal integer, optionally in double quotes (`3` or `"3"`); otherwise `precondition_failed` and nothing changes.

### Requirement: BKG-16 Waitlist promotion
After a confirmed booking is cancelled or its slot changes, the server SHALL go through the room's waitlisted bookings in id order and confirm each one that, at that moment, overlaps no confirmed booking of the room, starts at or after now, and whose user has fewer than 3 confirmed bookings ending after now. Each confirmed one counts for the ones after it. Promotion adds 1 to the promoted booking's version. A waitlisted booking that is not promoted stays waitlisted.

#### Scenario: promotion in order
- **GIVEN** confirmed booking 1 (10:00-11:00), waitlisted 2 (10:00-11:00, user B) and 3 (10:30-11:30, user C), all upcoming
- **WHEN** booking 1 is cancelled
- **THEN** 2 is confirmed (version 2) and 3 stays waitlisted, because it overlaps 2

### Requirement: BKG-17 List
`GET /bookings` SHALL return 200 with `{"items": [BOOKING...], "next_cursor": STRING-or-null}`: the caller's own bookings (the admin: everyone's), sorted by start, then id. Query parameters, each optional: `room_id=N` (that room only; N a decimal integer), `status=confirmed|waitlisted|cancelled`, `from=TS` and `to=TS` (only bookings with end after `from` and start before `to`), `limit=N` (1 to 100, default 20), `cursor=C` (from a previous `next_cursor` of the same query; the page continues after the previous one). An invalid value is `validation` with the parameter's name as `field`, checked in the order listed. `next_cursor` is null when nothing follows. Paging with no writes in between SHALL return every matching booking exactly once.

### Requirement: BKG-18 Idempotent create
A `POST /bookings` with an `Idempotency-Key` header (1 to 64 printable ASCII characters; other values are not tested) SHALL be remembered per user with its response. A later request by the same user with the same key and an equal body (equal as JSON values: member order and spacing do not matter; bodies that are not JSON are compared as bytes) SHALL get the same status and body again (and its headers `ETag` and `Location`, if any) without doing anything, even if the state has changed since; with a different body it is `idempotency_mismatch`. The key is looked up after step (4) of BKG-4, and every response from step (7) on is remembered, errors included. Different users' keys are independent. Keys survive restarts.

## Durability and concurrency

### Requirement: BKG-19 Restart
Users, tokens, rooms, bookings, ids and idempotency keys SHALL survive the server being stopped with SIGTERM and started again on the same `DATA_DIR`.

### Requirement: BKG-20 Concurrency
Concurrent requests SHALL behave as if run one at a time in some order: of 20 concurrent creates of the same free slot by different users, exactly one is confirmed (the others get `conflict`, or `waitlisted` when they asked for it); 10 concurrent creates with one idempotency key make one booking.

### Requirement: BKG-21 Crash safety
A write that has received its 2xx response SHALL survive the process being killed with SIGKILL immediately after.
