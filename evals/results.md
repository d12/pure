# Eval results

One row per app and language per run, newest run first. Written by the pure-evals skill (`evals/README.md`). Tokens are the sub-agent total (mostly cache reads); time is the builder's wall time.

| Run | Commit | App | Language | Tests | Requirements | Time | Tokens | Tool calls | Lines |
|---|---|---|---|---|---|---|---|---|---|
| lean-l3 | lean page | ledger | pure | 37/37 | 17/17 | 4.3 min | 99k | 13 | |
| lean-l2 | lean page | ledger | pure | 37/37 | 17/17 | 4.6 min | 107k | 19 | |
| lean-l1 | lean page | ledger | pure | 37/37 | 17/17 | 4.4 min | 96k | 14 | |
| lean-b3 | `261b2b6` | ledger | pure | 36/37 | 15/17 | 3.9 min | 96k | 14 | |
| lean-b2 | `261b2b6` | ledger | pure | 37/37 | 17/17 | 4.1 min | 99k | 12 | |
| lean-b1 | `261b2b6` | ledger | pure | 37/37 | 17/17 | 4.4 min | 99k | 12 | |
| recipe-m1a | migration recipe | bookings-changes | pure | 37/37 | 26/26 | 3.2 min | 117k | 24 | |
| guide-h1a | design guide | tasks-api | pure | 21/21 | 15/15 | 3.1 min | 94k | 12 | |
| guide-g1b | design guide | ledger | pure | 37/37 | 17/17 | 4.4 min | 96k | 12 | |
| guide-g1a | design guide | ledger | pure | 37/37 | 17/17 | 4.4 min | 94k | 12 | |
| split-e1b | split pages | tasks-api | pure | 21/21 | 15/15 | 3.4 min | 100k | 11 | |
| split-d1b | split pages | ledger | pure | 37/37 | 17/17 | 4.8 min | 102k | 13 | |
| split-e1a | split pages | tasks-api | pure | 21/21 | 15/15 | 3.5 min | 97k | 13 | |
| split-d1a | split pages | ledger | pure | 37/37 | 17/17 | 4.0 min | 95k | 14 | |
| split-d0a | `c4564bf` | ledger | pure | 37/37 | 17/17 | 4.1 min | 97k | 11 | |
| chk-c1b | check.py | tasks-api | pure | 21/21 | 15/15 | 3.0 min | 94k | 14 | |
| chk-c0b | `c4564bf` | tasks-api | pure | 21/21 | 15/15 | 8.3 min | 102k | 16 | |
| chk-c1a | check.py | tasks-api | pure | 21/21 | 15/15 | 3.7 min | 105k | 13 | |
| chk-c0a | `c4564bf` | tasks-api | pure | 21/21 | 15/15 | 5.3 min | 91k | 13 | |
| srv-s1c | server card | tasks-api | pure | 21/21 | 15/15 | 7.6 min | 111k | 24 | |
| srv-s1b | server card | tasks-api | pure | 21/21 | 15/15 | 6.8 min | 112k | 18 | |
| srv-s1a | server card | tasks-api | pure | 21/21 | 15/15 | 4.3 min | 110k | 18 | |
| srv-b0b | `8675b02` | tasks-api | pure | 21/21 | 15/15 | 6.4 min | 120k | 14 | |
| srv-b0a | `8675b02` | tasks-api | pure | 21/21 | 15/15 | 4.4 min | 107k | 20 | |
| change3b | `8675b02c8` | bookings-changes | pure | 37/37 | 26/26 | 3.9 min | 119k | 29 | 722 |
| change3a | `8675b02c8` | bookings-changes | pure | 37/37 | 26/26 | 3.8 min | 119k | 31 | 720 |
| read-r1c | library card | ledger | pure | 37/37 | 17/17 | 4.9 min | 100k | 11 | |
| read-r1b | library card | ledger | pure | 37/37 | 17/17 | 4.1 min | 96k | 12 | |
| read-r1a | library card | ledger | pure | 37/37 | 17/17 | 4.9 min | 104k | 13 | |
| change2 | `0d2fa1807` | bookings-changes | pure | 37/37 | 26/26 | 5.3 min | 119k | 38 | 760 |
| change2 | `0d2fa1807` | bookings-changes | rust | 37/37 | 26/26 | 2.3 min | 89k | 16 | 1320 |
| change2 | `0d2fa1807` | bookings-changes | python | 37/37 | 26/26 | 2.1 min | 82k | 14 | 1545 |
| change1 | `d3e10a546` | bookings-changes | pure | 36/36 | 25/25 | 3.5 min | 102k | 26 | 713 |
| change1 | `d3e10a546` | bookings-changes | rust | 36/36 | 25/25 | 2.4 min | 89k | 17 | 1281 |
| change1 | `d3e10a546` | bookings-changes | python | 36/36 | 25/25 | 1.9 min | 81k | 17 | 881 |
| proc-p1b | fewest calls | ledger | pure | 37/37 | 17/17 | 5.2 min | 113k | 14 | |
| proc-p1a | fewest calls | ledger | pure | 37/37 | 17/17 | 5.0 min | 114k | 12 | |
| proc-p2b | spec as tests | ledger | pure | 37/37 | 17/17 | 5.1 min | 112k | 14 | |
| proc-p2a | spec as tests | ledger | pure | 37/37 | 17/17 | 4.6 min | 109k | 14 | |
| tune-i2b | lib docs | ledger | pure | 37/37 | 17/17 | 3.8 min | 105k | 20 | |
| tune-i2a | lib docs | ledger | pure | 37/37 | 17/17 | 4.2 min | 106k | 17 | |
| tune-v2b | quickstart | ledger | pure | 37/37 | 17/17 | 4.7 min | 112k | 22 | |
| tune-v2a | quickstart | ledger | pure | 37/37 | 17/17 | 4.7 min | 115k | 19 | |
| tune-v0b | `def95f8` | ledger | pure | 37/37 | 17/17 | 4.8 min | 111k | 16 | |
| tune-v0a | `def95f8` | ledger | pure | 37/37 | 17/17 | 3.9 min | 104k | 14 | |
| hard2 | `c89a629` | bookings | pure | 30/30 | 21/21 | 6.1 min | 143k | 30 | |
| hard1 | `ceb06d616` | bookings | pure | 30/30 | 21/21 | 8.0 min | 186k | 32 | 545 |
| hard1 | `ceb06d616` | bookings | rust | 30/30 | 21/21 | 6.0 min | 98k | 11 | 1057 |
| hard1 | `ceb06d616` | bookings | python | 30/30 | 21/21 | 5.4 min | 77k | 11 | 701 |
| diag3 | `1f374ed6` | ledger | pure | 37/37 | 17/17 | 4.2 min | 108k | 16 | |
| diag2 | `fbb8647` | ledger | pure | 37/37 | 17/17 | 6.0 min | 135k | 32 | |
| diag1 | `fbb8647` | ledger | pure | 37/37 | 17/17 | 5.1 min | 131k | 30 | |
| smoke1 | `d52eb6b34` | ledger | pure | 37/37 | 17/17 | 5.0 min | 124k | 39 | 267 |
| smoke1 | `d52eb6b34` | ledger | rust | 37/37 | 17/17 | 1.8 min | 63k | 7 | 435 |
| smoke1 | `d52eb6b34` | ledger | python | 37/37 | 17/17 | 1.4 min | 59k | 6 | 259 |

Notes: smoke1 (2026-12-14) was the first run, ledger only. Every build passed every case, so ledger separates languages on cost, not correctness. The Pure builder's 267 lines include a 37-line Python checker it wrote (`t/ref.py`).

Notes: diag1-3 (2026-12-15) were Pure-only ledger reruns that diagnosed the gap; builders in diag2, diag3 and hard1 also wrote a call-by-call trace after finishing (one extra call each). diag2's trace: 9 of 32 calls hand-counting close parens, 7 learning the CLI model and library. PR 335 (paren repair, CLI template, library table) took diag3 to 16 calls (no compile errors, 6 learning calls). hard1 (bookings, the hard app): every build passed 30/30 after two cases the spec did not support were removed (unknown members of POST /users; `room_id=0` in the list), re-graded; Pure's 32 calls were 15 learning (server entry, flags, JSON reading, how a server reads ADMIN_TOKEN), 8 writing, 1 paren error fixed by `--fix-parens`, 3 own logic slips; Rust and Python looked nothing up.
hard2 (Pure only, after PR 337): built on `framework/examples/api.pure` in one pass; 14 of 30 calls still read library APIs (query presence, trim set, whether index nth returns rows, step limits), which the next PR documents; one paren slip fixed by `--fix-parens` in one call.

Onboarding tuning (2026-12-15, Nat: tune how agents learn Pure, starting with ledger; every builder wrote a trace): v0 = the brief pointing at docs/language.md (main at def95f8); v2 = a 9 KB quickstart (syntax, semantics, library table, idioms; same text as language.md sections 3, 4, 7) as the starting doc, though BRIEF.md in the workspace still named language.md so both builders read both; i2 = v0 plus one-line docs with edge semantics on ~30 library calls and a tree-totals idiom. All 37/37. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): v0 5/3/2/1/3/4 and 4/3/2/0/5/5; v2 7/2/1/0/5/5 and 8/5/0/0/5/5; i2 6/2/0/0/6/3 and 6/2/1/1/5/4. Reading: a shorter doc does not help (and two docs that overlap cost a read); every build is now in a 14-22 call, 104-115k token, 3.8-4.8 min band, inside run-to-run noise; what remains is about 5 learning calls (language.md, the template, `pure map` of 2-4 libraries, one source read) and testing, which Rust and Python also do.

Notes: change1 and change2 (2026-12-15) are `bookings-changes`: an agent takes the passing hard1 build in its language and makes four change requests (buffer time, check-in, a usage report, admin bookings for a user), committing each. Every `CHG-n` commit of every build passed exactly the cases up to that change. change1 had no upgrade requirement and 36 cases; its Pure build changed the stored table layout without a migration, so the new server refused the old data (graded later with the upgrade case: Pure 36/37, Rust and Python 37/37). CHG-5 (upgrade in place, a 37th case) was added for change2: the Pure builder declared the old layouts with `(migration ...)` forms and ran `pure migrate` in `run`; Rust and Python needed only defaults for missing JSON members. Pure's extra calls in change2: about 9 fixing paren slips inside long nested `if` chains (routing, method tables, guards), whose compiler hint points at the end of the form rather than at the slip, and about 3 learning migrations. Compared with building from scratch (hard1: Pure 1.9x Rust's tokens, 2.9x its calls), change1 cost Pure 1.15x Rust's tokens and 1.5x its calls.
Process guidance (2026-12-15; Nat: tune how agents work, not only what they read; all four builders ran at once, so times are inflated): main at `c4003c6` plus a section 0 in the toolchain's docs/language.md. p1 = "fewest calls": learn in one call, one `pure map` over every library, write the whole program in one write, one check script rerun after each fix, `--fix-parens`, finish in one call. p2 = "spec as Pure tests": a `(test ...)` per spec example and error rule, `pure test` as the loop, one end-to-end run at the end. All 37/37. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): p1 3/3/0/0/4/2 and 5/1/0/0/6/2; p2 5/2/1/0/4/2 and 5/1/2/0/3/3. Reading: p1 cut calls a little (12-14 vs 14-16 for v0 and 14-22 over the six tuning runs) with no compile errors, so its text is now section 0 of docs/language.md; p2 changed nothing (builders still checked by shell, and wrote more code: 16-18 KB vs 14-15 KB). Tokens did not move with either (109-114k vs 104-115k): a builder's tokens are its context, about 58k fixed (an agent that only says OK) plus what it reads and writes, and Pure's ~50k on top (Rust and Python ~5k) is language.md (~6k), the library index (`pure map` of five libraries is 21 KB, ~6k), the program (~5k) and the reasoning about a design without recursion. Fewer round trips do not shrink that; reading less does.

Reading less (2026-12-15; three builders at once): main at `fbab5cc` plus a 3 KB library card in docs/language.md section 7 (every call a text program needs, with parameters, result and edge cases) in place of the library table, and section 0 telling builders not to map whole libraries (`pure map` of the five libraries a CLI needs is 21 KB). All 37/37. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): 4/1/0/0/4/4, 3/1/1/1/3/3, 4/1/0/0/4/2. Tokens 96-104k (mean 100k) vs 109-114k (mean 112k) for the four process runs before it and 104-115k over the six tuning runs: the first change that moved tokens below the band, about 10%. Calls 11-13. Builders read language.md, the template and at most one targeted lookup; the one run-time bug was `bytes.nth-byte-pos` with k = 0 (now on the card).

change3a/b (2026-12-15): Pure only, two at once, after PR 344 (the paren hint names the slipped line inside a form) and PR 342 (language.md section 0). Calls 38 -> 31 and 29; BUILD-ERR calls 9 -> 3 and 0; tokens unchanged at 119k. Both still spend 4-6 calls learning migrations for CHG-5 (`pure serve` refuses a changed layout; old layouts declared as `-v1` tables, `pure migrate` in `run`), which Rust and Python do not need. One builder's own harness hid the load error behind "connection refused" and it ran the server by hand to read it.

Server card (2026-12-15; five tasks-api builders at once, the first Pure tasks-api builds): b0 = main with the library card from PR 345; s1 = plus a 3 KB server card in docs/language.md section 8 (request, response, JSON in/out, dates). All 21/21. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): b0 6/3/2/0/7/2 and 7/1/0/0/4/2; s1 6/1/4/1/4/2, 6/2/2/0/6/2, 6/3/2/0/10/3. Tokens 107-120k (mean 113k) vs 110-112k (mean 111k): no change. Unlike ledger, server builders still looked things up with the card: body limits and spooling (413), `T.next-id`, which file a prefix lives in (the template did not load `lib/sys.pure`), serve flags; those are now on the card and the template loads every library the cards name. The calls that grew were TEST: each builder wrote its own HTTP check script, and with five servers on one machine fixed ports collided (one builder's `pkill -f` stopped two other runs' servers), so the TEST counts here are inflated. Run server builds one at a time; a check-script template (free port, kill by pid) is the next candidate.

Server check template (2026-12-15; one builder at a time, alternating baseline and variant): c0 = main after PR 348; c1 = plus `framework/examples/check.py` (starts the builder's server on a free port with a fresh DATA_DIR, shows its output if it fails to start, stops only its own process group, `restart(kill=True)`, subset-matching `check`, prints only failures), named in language.md sections 0 and 8. All 21/21. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): c0 4/1/2/0/4/2 and 5/2/2/0/6/1; c1 4/3/2/0/2/2 and 5/3/2/0/2/2. TEST calls 4-6 -> 2, wall time 5.3 and 8.3 -> 3.7 and 3.0 min (the baseline builders lost minutes to a bash `wait` that waited on their own server, and to fixed ports), tokens unchanged (91-102k vs 94-105k), and the c1 builders checked more (70-80 cases each). Run one at a time, these sequential baselines are also cheaper than the parallel runs above (13-16 calls, 91-102k vs 14-20, 107-120k). Two builders noted that language.md (28 KB) came back cut off when printed together with other files.

Split language page (2026-12-15; one builder at a time): docs/language.md had grown to 28 KB and two builders reported it cut off when printed with other files. Split into the core page (19 KB: how to work, syntax, semantics, tests, the CLI program model and library card, commands) and docs/lang-server.md (8 KB: tables, the server entry, the server card, check.py), with section 0 telling builders to read each file whole with the file tool. All builds pass. Ledger: baseline 11 calls/97k, split 14/95k and 13/102k; tasks-api: split 13/97k and 11/100k vs the check.py runs on the unsplit page 13/105k and 14/94k. Calls by kind (LEARN/WRITE/BUILD-ERR/RUN-BUG/TEST/OTHER): d0a 3/2/0/0/3/3; d1 4/1/2/0/4/3, 4/2/0/0/4/3; e1 5/2/2/0/2/2, 6/1/0/0/1/3. Cost is unchanged on both apps (inside run-to-run noise); no builder reported a cut-off page, and server builders read only what they need. Builders' notes fixed here: the API template's `pos-id` accepted `+1` (now `text.all-digits`, also on the card) and the server page says which field types a table stores.

Design guide (2026-12-15; Nat: agents need help solving problems without recursion, but every guide costs tokens; one builder at a time): "Loops in place of recursion" in docs/language.md section 6 (1.7 KB, about 450 tokens read by every builder): a table translating loop variables, array updates, early exit, recursive walks and parsers, memoised recursion and name trees into Pure loops, and `ta.groups` in examples/tally.pure as a tested worked example (a state record whose arrays update in place). All pass. Ledger 12 calls/94k and 12/96k against 11/97k, 14/95k, 13/102k for the three builds before it (mean 95k vs 98k, calls 12 vs 12.7), with no compile errors and no behaviour bugs in either; both builders said they used the state-record pattern and the tree idiom directly. tasks-api 12/94k against 13/97k and 11/100k: the guide costs servers nothing measurable. Inside run-to-run noise, but it does not add cost, so it stays inline rather than on demand.

Migration recipe (2026-12-15; one builder): `docs/lang-server.md` gained a 1 KB recipe for changing a table that already holds data (the old layout renamed `-v1`, a row function, `(migration ...)`, `pure migrate` before `pure serve` in `run`), checked end to end. bookings-changes Pure: 24 calls / 117k / 3.2 min, 37/37, against 31 and 29 calls / 119k / 3.8-3.9 min for change3a/b. The builder still opened docs/tables.md once, but the upgrade worked first time ("lang-server.md had the exact recipe"); one paren slip, fixed by `--fix-parens`. One run, so within noise on tokens; calls and time down. Evidence: evals/migrate-recipe in the project files.

Lean page (2026-12-15; six ledger builders at once, after `evals/syntax` showed an 11 KB page cut a small write probe's wall time 16%): `docs/language.md` cut from 21.6 to 17.7 KB by moving what only changes to the repository's apps need (`pure map`, layout, summaries, app commands, the reading table) to a separate page. Ledger: 249 s/98k/12.7 calls with the current page against 267 s/101k/15.3 with the lean one, correctness 36-37/37 either way. No gain on an app build, as with the split pages before (PR 358): what the write probe saved was sections an app build needs (the CLI program, library card, idioms). Not shipped.

