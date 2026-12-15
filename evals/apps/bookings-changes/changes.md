# bookings: change requests

The service in `SPEC.md` is live. Make these four changes, in order, and keep its data across the upgrade (CHG-5). Each one amends `SPEC.md`: where a change says nothing, `SPEC.md` still holds, and everything that worked before keeps working except where a change says otherwise. Requirement ids are `CHG-n`; the scenarios are examples, not the test cases.

## Change 1

### Requirement: CHG-1 Buffer time between bookings
A room SHALL have a member `buffer`: the minutes that must stay free between two confirmed bookings of the room, an integer that is one of 0, 15, 30, 45 or 60. It is part of the room shape (BKG-6) everywhere a room is returned. In `POST /rooms` it is optional (default 0); it is validated after `days` and before any unknown member (which still fails in bytewise order of name), and anything else (a string, a boolean, 20, -15, 75) is `validation` with field `buffer`. `PATCH /rooms/ID` may change it; changing it does not affect existing bookings.

Two bookings `[s1, e1)` and `[s2, e2)` of a room with buffer B minutes SHALL *clash* when `s1 < e2 + B` and `s2 < e1 + B`. Clashing replaces overlapping everywhere the spec uses it for bookings of a room: create (BKG-11 rule 2: `conflict`, or `waitlisted`), reschedule (BKG-13: `conflict`) and waitlist promotion (BKG-16). The room's buffer at the time of the check applies. With buffer 0 this is the old rule (touching bookings do not clash).

Availability (BKG-9) SHALL treat each confirmed booking as covering `[start - B, end + B)`, so that a slot inside a free interval can be booked without clashing.

#### Scenario: buffer
- **GIVEN** a room with `buffer` 30 and a confirmed booking 10:00-11:00
- **THEN** 11:30-12:00 can be booked, 11:15-12:00 is `conflict`, and availability lists 11:30 as the start of the next free interval

## Change 2

### Requirement: CHG-2 Check-in
A booking SHALL have a member `checked_in`: `null` until it is checked in, then the timestamp of the check-in. It is part of the booking shape (BKG-10) everywhere a booking is returned, including responses remembered for idempotency keys from now on.

`POST /bookings/ID/check-in` SHALL check a booking in (a new known path, BKG-5; only POST). It follows the same check order, visibility and `If-Match` handling as cancel (BKG-4, BKG-12, BKG-15); a body is ignored. Rules, in order:
1. a booking that is not `confirmed` is `invalid_state`;
2. a booking already checked in is `invalid_state`;
3. now before 15 minutes ahead of `start`, or at or after `end`, is `outside_window` (409, a new error code).

On success it sets `checked_in` to now, adds 1 to `version` and returns 200 with the booking (and its `ETag`). A checked-in booking SHALL NOT be cancelled (`invalid_state`) or have its `start` or `end` changed (`invalid_state`, in the place BKG-13 checks whether a slot may change); its `title` may still change.

#### Scenario: window
- **GIVEN** a confirmed booking 10:00-11:00
- **THEN** a check-in at 09:44:59 is `outside_window`, at 09:45:00 it succeeds with `checked_in` `"...T09:45:00Z"` and version 2, and a second check-in is `invalid_state`

## Change 3

### Requirement: CHG-3 Room usage report
`GET /rooms/ID/usage?from=DATE&to=DATE` (a new known path, BKG-5; only GET) SHALL be admin only: a user gets `forbidden` (step 4 of BKG-4, so before an unknown room's `not_found`). `from` and `to` are dates `YYYY-MM-DD`, both required, validated in that order (`validation` with the parameter's name as `field`); `to` before `from`, or more than 30 days after it, is `validation` on `to`. It SHALL return 200 with:

```
{"room_id": ID, "from": DATE, "to": DATE,
 "days":  [{"date": DATE, "bookings": N, "minutes": N, "checked_in": N}, ...],
 "users": [{"user_id": ID, "bookings": N, "minutes": N}, ...]}
```

It counts the room's **confirmed** bookings whose `start`, in the room's local time (BKG-8), falls on a date from `from` to `to` inclusive; `minutes` is the sum of their lengths and `checked_in` the number of them that are checked in. `days` has one entry for every date in the range, in order, zeros included. `users` has one entry for each user with at least one counted booking, sorted by `minutes` (most first), then `user_id`. Now plays no part.

## Change 4

### Requirement: CHG-4 The admin books for a user
`POST /bookings` by the admin SHALL be allowed (it was `forbidden`) when the body names the user with `user_id`: an integer naming an existing user, validated after `waitlist` (`validation` with field `user_id` if missing or invalid). The booking belongs to that user (its `user_id`, their visibility and list) and is created by the BKG-11 rules, except that the quota (rule 3) is not checked. For a user's own request `user_id` stays an unknown member (it fails as one). A booking the admin made counts toward the user's quota afterwards like any other. Idempotency keys (BKG-18) work for the admin too, as the admin's own keys, independent of every user's.

## Throughout

### Requirement: CHG-5 Upgrade in place
The changed service SHALL start on a `DATA_DIR` written by the service as it was before these changes (this repository's first commit) and keep everything in it: users and tokens, rooms (read back with `buffer` 0), bookings (with `checked_in` null), the id sequences and idempotency keys (a response remembered before CHG-2 may be replayed without `checked_in`). The grader only starts `run`, so any upgrade step SHALL happen inside it.
