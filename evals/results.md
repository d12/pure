# Eval results

One row per app and language per run, newest run first. Written by the pure-evals skill (`evals/README.md`). Tokens are the sub-agent total (mostly cache reads); time is the builder's wall time.

| Run | Commit | App | Language | Tests | Requirements | Time | Tokens | Tool calls | Lines |
|---|---|---|---|---|---|---|---|---|---|
| smoke1 | `d52eb6b34` | ledger | pure | 37/37 | 17/17 | 5.0 min | 124k | 39 | 267 |
| smoke1 | `d52eb6b34` | ledger | rust | 37/37 | 17/17 | 1.8 min | 63k | 7 | 435 |
| smoke1 | `d52eb6b34` | ledger | python | 37/37 | 17/17 | 1.4 min | 59k | 6 | 259 |

Notes: smoke1 (2026-12-14) was the first run, ledger only. Every build passed every case, so ledger separates languages on cost, not correctness. The Pure builder's 267 lines include a 37-line Python checker it wrote (`t/ref.py`).
