# Eval results

One row per app and language per run, newest run first. Written by the pure-evals skill (`evals/README.md`). Tokens are the sub-agent total (mostly cache reads); time is the builder's wall time.

| Run | Commit | App | Language | Tests | Requirements | Time | Tokens | Tool calls | Lines |
|---|---|---|---|---|---|---|---|---|---|
| hard2 | `14cd3d5b` | bookings | pure | 30/30 | 21/21 | 6.1 min | 143k | 30 | |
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
