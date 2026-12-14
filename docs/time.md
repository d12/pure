# Time: instants, calendars, time zones

`lib/time.pure` (calendar, durations, formatting, parsing) and `lib/tz.pure` (time zones over the pinned database in `lib/tzdata.pure`) are the language's time library. They are standard library, not framework: nothing here knows about HTTP, and contracts, jobs and the framework all use them. Localized names and formats are in `framework/i18n.pure` (`docs/i18n.md`).

```
; load: lib/bytes.pure lib/time.pure lib/tzdata.pure lib/tz.pure
(def when ((r req)) bytes (tz.format "%a %b %-d %Y %-I:%M %p %Z" (tz.find "America/New_York") (. req now r) (time.en)))
```

## Representation

| Thing | Value |
|---|---|
| instant | int, milliseconds since 1970-01-01T00:00:00Z (UTC, no leap seconds): the host's `now` |
| wall-clock time | int, milliseconds counted from 1970-01-01 00:00 on some clock (`tz.local z t` turns an instant into one) |
| date | int, days since 1970-01-01 (`time.days t`); `time.civil z` gives a `time.date` record (y m d) |
| duration | int ms: `time.second`, `time.minute`, `time.hour`, `time.day`, `time.week` |
| zone | int, the offset of its record in `tzdata.blob` (`tz.find name`, -1 when unknown; `tz.zone name` falls back to UTC) |

Ints rather than records: instants compare, subtract and store (a table field, a key) as they are, cost nothing to pass, and proofs see plain bit-vectors. Every calendar function works on instants and wall-clock times alike, because calendar arithmetic does not care which clock it reads; `lib/tz.pure` converts between the two. The calendar is proleptic Gregorian for years of any sign, as ISO 8601 and Ruby use.

## `lib/time.pure`

- **Calendar:** `days-from-civil y m d`, `civil z`, `leap y`, `month-days y m`, `valid-date y m d`, `weekday z` (0 = Sunday), `yday z`. H. Hinnant's algorithms: no tables, no loops, a 400-year era of 146,097 days.
- **Instants:** `days t`, `ms-of-day t`, `at y mo d h mi s`, `parts-of t` (a `time.parts` record), `fdiv`/`fmod` (floor division: `%` follows the dividend's sign, so `-1 ms` is 1969-12-31 only with `fdiv`).
- **Calendar steps** (Rails' `>>`, `next_month`, `beginning_of_*`): `add-months t n` clamps the day (Jan 31 + 1 month = Feb 28 or 29) and keeps the time of day, `add-years`, `add-days`, `start-of-day`, `start-of-week` (Monday), `start-of-month`, `start-of-year`, `end-of-day`, `end-of-month`, `months-between a b`.
- **Formatting:** `iso t` (`2026-12-13T21:27:26.000Z`, what Rails puts in JSON), `iso-at t off` (`...-05:00`), `iso-date z`, `http-date t` (IMF-fixdate, for `Last-Modified`), `offset off colon`, and `format fmt w off abbr names`: strftime with `%Y %C %y %m %d %e %j %H %k %I %l %M %S %L %N %p %P %A %a %B %b %h %u %w %z %:z %Z %s %% %F %T %D %R` and the `-` flag (`%-d`). Names come from a `time.names` record of `|`-separated lists (`time.en`, or `i18n.names loc`). Unknown directives are copied. The format is one `flat` pass: each byte's role (literal, directive start, part of a directive) is decided by replaying the run of `%`, `-` and `:` just before it.
- **Parsing:** `parse-iso s` gives `(sum time.parsed (at (t int)) (wall (w int)) (bad))`: `at` when the text has `Z` or an offset, `wall` when it has none (the caller chooses the zone: `tz.parse`), `bad` otherwise. Accepted: `YYYY-MM-DD`, then optionally `T`, `t` or a space, `HH:MM`, optional `:SS` and a fraction of any length (cut to ms), then optionally `Z`, `+HH:MM`, `+HHMM` or `+HH`. Fields are range-checked (the day must exist; hour 0-23; no leap second 60; offsets below 24 h). `parse-utc s bad`, `parse-http-date s bad`.

## `lib/tz.pure` and the database

`lib/tzdata.pure` is generated: `python3 tools/tzgen.py > lib/tzdata.pure` reads the compiled TZif files of every zone and link (here tzdata 2026e from `/usr/share/zoneinfo`: 496 names, 446 distinct zones, 18,993 transitions) into one 212 KB bytes literal. The generator keeps each zone's recorded transitions up to the point where its POSIX footer rule (`EST5EDT,M3.2.0,M11.1.0`) reproduces the rest, stores the rule, and checks every zone against Python's `zoneinfo` (every transition and a second either side, plus 680 instants from 1900 to 2100) before it writes anything. Layout: in `tools/tzgen.py`.

Why a literal in the repository and not the machine's zoneinfo: a conversion is then a pure function of the code, the same on the laptop, the sandbox and Graviton, in tests and in production. A new tzdata release is an ordinary edit: the literal's hash changes, and exactly the tests that read a zone rerun. The rule takes over after the last recorded transition, so there is no 2037 cliff (`tz-matches-zoneinfo` checks instants up to 2500).

- `tz.find name` (IANA names and links, binary search), `tz.zone name`, `tz.count`, `tz.name-at k` (for a zone picker).
- `tz.period-at z t` (offset in seconds, DST flag, abbreviation), `tz.offset`, `tz.abbr`, `tz.local z t` (instant to wall clock).
- `tz.utc z w` (wall clock to instant) is the one conversion that is not a function of the instant. A wall time in a spring-forward gap does not exist: it is read with the offset before the gap, so New York's 02:30 on 2026-03-08 is 03:30 EDT (Rails, Java and JavaScript do the same). One in a fall-back overlap exists twice: the earlier instant is taken (Rails' default).
- `tz.at z y mo d h mi`, `tz.format fmt z t names`, `tz.iso z t`, `tz.parse z s` (Rails' `Time.zone.parse`: a text without offset is on the zone's clock).
- Calendar arithmetic on the wall clock: `tz.add-days` (one day later is the same wall time, 23 or 25 hours away across DST, as Rails' `1.day`), `tz.add-months`, `tz.start-of-day`, `tz.start-of-week`, `tz.start-of-month`, `tz.days-apart`.

## One zone as a value: `lib/zone.pure`

A program that needs one zone, such as a front end compiled to WebAssembly, carries that zone's record and not the
whole database. The whole database is 212 KB of data, 63 KB gzipped, in a module. `zone.of NAME` cuts the zone's
record out of `lib/tzdata.pure`. It is 17 bytes for UTC, under 200 for Asia/Kolkata, and about 2 KB for Europe/Paris
with its history since 1900. `zone.hex-of NAME` is the same as text, for a response body. `zone.read HEX` takes it
back and falls back to UTC when the lengths don't agree. `zone.offset`, `zone.local`, `zone.period-at`, `zone.format`
and `zone.iso` are `lib/tz.pure`'s rules over the record, including the POSIX rule for later years. Only `zone.of` and
`zone.hex-of` read the database, so a module that never calls them leaves it out (`examples/when.pure`: 15 KB gzipped
with i18n). The tests compare 400 instants from 1900 to 2100 against `lib/tz.pure` for New York, Paris, London, Sydney,
Kolkata, Lord Howe (30-minute DST) and Chatham (+12:45). A garbled record reads zeros and never traps.

## Proofs and tests

| Claim | Result |
|---|---|
| `time-weekday-range`: a weekday is in [0, 7) for every day number | proved, 0.6 s |
| `time-clamped-day-valid`: `add-months`' clamp gives a day that exists, for every year, month and day | proved, 6 ms |
| `wrong-time-add-month-is-30-days` | refuted |

The calendar's round trips divide 64-bit values by constants. Neither the own solver nor Z3 settles them within their budgets (the round trip over ±2,000 days sits at the 11 s timeout; `fmod` by a constant comes back unknown), so tests cover them: `time-every-day-roundtrips` checks every day from 1600-03-01 to 2400-02-29, two whole 400-year eras, back to its number and to the next date; outside one era the algorithm only adds `era * 146097`, so every era behaves alike. `time-iso-roundtrip` formats and parses 20,000 instants across years 35-9858.

Zone code has no proofs: a claim that reaches a zone reads the database. A literal over 4 KB is now an opaque constant of its exact length in SMT, named by its content (`src/smt.c`); spelling 212 KB out as nested stores took 220 s per claim before. So claims through `tz.*` are cheap but say nothing about the data. Tests check zones instead: 288 vectors from Python's `zoneinfo` across 24 zones (among them Lord Howe's half-hour DST, Troll's two-hour DST, Casablanca, Chatham and Apia; instants up to 2500), New York's gap and overlap, southern-hemisphere rules, and `local(utc(local t)) = local t` every 3 hours over 3 years in 6 zones.

## Measurements

`build/pure run` loops on the sandbox Xeon, 17 ms process start subtracted: `tz.offset` 90 ns (recorded transitions; binary search over 64-bit times), 130 ns (rule years); `tz.find` 0.25 µs; `time.civil` 21 ns; `time.parse-iso` with an offset 70 ns; `time.iso` 1.3 µs; `i18n.l` (French, Paris, default format) 1.5 µs.

## Not done

Leap seconds (none, like Ruby and POSIX); week-based years (`%G %V`) and `%U %W`; parsing formats other than ISO 8601 and IMF-fixdate (Rails' `Time.zone.parse` guesses many); durations as calendar records (`1.month + 2.days`); Rails' 151 friendly zone names (`"Eastern Time (US & Canada)"`).
