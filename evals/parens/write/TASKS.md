# Functions to write in `kit.pure`

Write these functions one at a time, in order. Names, parameters and results are what a test suite will call, so keep them
exactly. Helpers of your own are fine.

## T1. `(def date-err ((s bytes)) bytes ...)`
Checks a date `YYYY-MM-DD`. Returns `""` when valid, else the first failing rule's name:
`"length"` (not 10 bytes), `"format"` (byte 4 or 7 is not `-`, or any other byte is not a digit 0-9), `"month"` (not 1..12),
`"day"` (below 1 or above the days of that month; February has 29 days in leap years: divisible by 4 and not by 100, or divisible by 400).

## T2. `(def user-json ((u user)) bytes ...)`
The record `user` is declared in the file. Output, with no spaces: `{"id":1,"name":"Ann","email":"a@x.io","age":30,"admin":true,"tags":["a","b"]}`.
Strings are JSON-quoted with escapes (`json.quote`). The `"age"` member is left out when age is 0. `admin` is `true` when nonzero, else `false`.
`tags` is an array of strings, `[]` when empty.

## T3. `(def route ((m bytes) (p bytes)) ...)`
Maps a method and a path to a number. ID is 1 to 18 digits with no leading zero.
GET /health 1; GET /users 2; POST /users 3; GET /users/ID 4; PUT /users/ID 5; DELETE /users/ID 6; GET /users/ID/posts 7; POST /users/ID/posts 8.
A path above with a method it does not list is 405. Any other path is 404 (also a trailing slash, an empty segment or a bad ID).

## T4. `(def fare (km age hour) ...)`
A taxi fare in cents for whole kilometres `km` (0 or more):
1. distance price: 250 covers the first 3 km (also 0 km); each km from the 4th to the 20th adds 120; each km beyond 20 adds 80;
2. at hours 7, 8, 16 and 17 that price is multiplied by 120/100 (rounded down);
3. then a child (age below 12) pays 0 when km is at most 5, else half (rounded down); otherwise a senior (age 65 or more) pays 70/100 of it (rounded down).

## T5. `(def roman (n) bytes ...)`
Roman numerals for 1 to 3999 (`1994` is `MCMXCIV`, `4` is `IV`, `3999` is `MMMCMXCIX`); `""` for anything else.

## T6. `(def csv-fields ((line bytes)) (arr bytes) ...)`
Splits one CSV line (no newlines in it) at commas. A field that starts with `"` is quoted: it runs to the closing `"`, commas
inside it are literal and `""` inside it is one `"`; the quotes are not part of the value, and whatever follows the closing
quote up to the next comma is appended as is. `""` (the empty line) is one empty field; `a,` is two fields `a` and `""`.
Example: `x,"a,b","say ""hi""",` gives `x`, `a,b`, `say "hi"`, `""`.

## T7. `(def version-cmp ((a bytes) (b bytes)) ...)`
Compares two versions made of dot-separated non-negative decimal integers (`1.10.0`): part by part numerically, a missing
part counts as 0, so `1.2` equals `1.2.0`. Returns -1, 0 or 1. Parts are at most 9 digits.

## T8. `(def wrap ((s bytes) width) bytes ...)`
Greedy word wrap: the words of `s` (runs of non-space bytes; ASCII space is the only separator) go on lines of at most `width`
bytes, one space between words on a line, lines joined by `\n` (none at the end). A word longer than `width` goes alone on its
own line. No words gives `""`.
