# Memory safety of the C implementation: sanitizers and fuzzing

Decided 2026-12-13 after `docs/rust.md`: the implementation stays in C, and the code that reads bytes Pure did not write is fuzzed under AddressSanitizer and UndefinedBehaviorSanitizer instead.

## Commands

```bash
make asan                      # build/pure-asan: ASan + UBSan build; run it on the tests you touch
make fuzz [FUZZ_SECS=60]       # every target for FUZZ_SECS each; FUZZ_TARGETS="http backup" to pick
build/fuzz TARGET --run FILE   # replay a saved input and print the sanitizer report
```

Use `make asan` when changing parsers, recovery, the allocator or the arenas, and `make fuzz` after changing any target below. Neither runs in CI (rapid-development rules).

## How the fuzzer works

`tests/fuzz.c` is in-tree, with no libFuzzer (the sandbox's clang has no fuzzer runtime, and the project avoids dependencies). gcc's `-fsanitize-coverage=trace-pc` calls `tests/fuzz-cov.c`, which counts AFL-style edges into a 64 KB map in shared memory. Each input runs in a forked child under a 5 s alarm, because `die()` exits and globals such as `dbmaps[]` fill up. A sanitizer report exits with 99; a clean refusal (`die`) is not a finding. An input that reaches a new edge or hit-count bucket joins the corpus. Seeds are built by the real writers at startup, so no binary corpus is committed.

| target | entry point | seeds |
|---|---|---|
| `http` | `process()` in `src/host.c` with `framework/http.pure`'s framer (`--frame http.framer`), pipelined requests into the `framework/examples/web.pure` router: the HTTP parser is Pure now (`docs/architecture.md`) | 5 request streams |
| `dbfile` | `dbfile_open()` recovery of a node log, then a walk of the recovered tree | a 12-commit log |
| `dbstore` | `dbstore_open()`: superblocks, CKPT, TXN replay, truncation; then a walk | 40 commits with checkpoints |
| `backup` | `bk_restore()` of a full backup, and of a full plus a mutated incremental, loading the tree | a full and an incremental |

**Hashes.** Every file format carries BLAKE3 hashes, so random damage is refused at the hash check and never reaches the decoders behind it. For `dbstore` and `backup`, half the inputs get their hashes recomputed after mutation. That reaches TXN replay and backup record decoding, and it stands for a file that Pure itself wrote wrongly, not for media damage. B+tree nodes are never forged this way. A node-log commit or CKPT record whose hash checks is trusted by design, because opening in place is O(1) and validating every node would make it O(size). Forged trees do crash the walk (seen in early runs), and that is the accepted boundary: the hash defends against damage, not against our own writer being wrong about trees.

## Results (sandbox Xeon, 4 cores)

| target | run | execs | corpus | finding |
|---|---|---|---|---|
| http | 60 s | 24,834 | 111 | **fixed:** `Content-Length` parsing with `strtoll` skipped `\r\n`, read the next line or past the buffer (ASan heap-buffer-overflow). An empty `Content-Length:` took its value from the body's first digits, which desynchronises a keep-alive connection. Now digits only, within the line; anything else is a 400. Found in under 20 s. |
| dbfile | 40 s | 11,110 | 89 | none |
| dbstore | 40 s | 11,705 (5,745 hashes fixed) | 121 | **fixed:** TXN replay trusted the key and value lengths inside a record whose hash checked and read past the record. `dbs_txn_ok` now checks the whole payload first, and recovery stops at a record that does not parse, as it does for a bad hash. |
| backup | 30 s | 11,634 (5,963 hashes fixed) | 69 | none: `bk_next` already bounds every varint and length |

Also fixed: four `memcpy(dst, NULL, 0)` calls (`ast.c`, `base.c`, `codegen.c`, `blake3.c`). They are undefined in C, and UBSan halted on them, which would have hidden every later report. `make dbstore-check` passes after the TXN change.

A one-off ASan + UBSan run over the tests of 11 examples found nothing (`docs/rust.md`). ASan cannot see inside Pure's own mmapped arenas, heap, node log or code region, so out-of-bounds accesses that stay inside those mappings go unseen.
