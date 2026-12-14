# Pure on macOS (Apple silicon)

macOS on arm64 is the developer target (M2 Pro). Everything below was written and checked without a Mac. Each part compiles and links against the real Darwin headers and libSystem, and the parts that can be checked elsewhere have been. It was then confirmed on Nat's M2 (macOS 26, Apple clang 21) on 2026-12-13: every step of `tests/macos-smoke.sh` passes (results below). The last section is the confirmation to re-run after changes.

## What differs from Linux

| Area | Linux | macOS | Where |
|---|---|---|---|
| JIT code region | `mmap` RWX | `MAP_JIT`; `pthread_jit_write_protect_np` toggled around each write; `sys_icache_invalidate` | `src/runtime.c` |
| Code pack (`$PURE_CACHE`) | executed in place from the file mapping | copied into the `MAP_JIT` region (unsigned file pages cannot execute) | `src/pack.c` |
| Slot, trace and arena tables | `0x1000_0000` | the first free 64 GB step from `0x10_0000_0000` up (the low 4 GB is `__PAGEZERO`; on macOS 26 something already sits at `0x10_0000_0000`), taken with `mach_vm_allocate(VM_FLAGS_FIXED)`, which fails rather than moves or replaces; code keys name the address | `src/codegen.c`, `src/runtime.c`, `src/os.c` |
| Readiness in `pure serve` | epoll | kqueue (level-triggered, read or write interest, like the epoll use) | `src/os.c`, `src/host.c` |
| `serve --workers N` | each worker binds its own `SO_REUSEPORT` socket, and the kernel balances connections across them | one listening socket bound before `fork` and shared (BSD `SO_REUSEPORT` sends every connection to one socket) | `src/host.c` |
| Durable commit | `fdatasync` | `fcntl(F_FULLFSYNC)` (macOS `fsync` stops at the drive's cache); falls back to `fsync` | `src/os.c` |
| Log preallocation | `fallocate` 64 MB ahead | none: plain appends (the existing fallback) | `src/os.c` |
| `accept4`, `SOCK_NONBLOCK`, `MSG_NOSIGNAL` | native | `accept` + `O_NONBLOCK`; `SO_NOSIGPIPE` | `src/os.c` |
| BLAKE3 4-lane transpose | `__builtin_shufflevector` (gcc 12+ and clang) | same | `src/blake3.c` |
| `pure build` | static ELF, `_start`, Linux `svc #0` | Mach-O (`src/macho.c`), see below | `src/elf.c`, `src/macho.c` |

### The Mach-O (`pure build ... -o OUT`, default on a Mac; `--target macos` elsewhere)

The kernel runs no static executables on Apple silicon, so the file is a minimal dynamic executable: `__PAGEZERO`, `__TEXT` (header and code), `__LINKEDIT` (empty symbol table and signature), `LC_LOAD_DYLINKER /usr/lib/dyld`, `LC_LOAD_DYLIB libSystem` (imported from nothing, bound to nothing), `LC_BUILD_VERSION` macOS 11.0, `LC_MAIN`. `main` saves x19–x30. It allocates the slot table and the 1 GB arena at the addresses the building `pure` chose, with the Mach traps `mach_task_self` (x16 = -28) and `_kernelrpc_mach_vm_allocate_trap` (x16 = -10, `VM_FLAGS_FIXED`), and traps if either is taken. Segments would slide with the PIE image, so the tables cannot be segments. Then it fills the slots with `adr`, parses argv, calls FN, prints with `write` (x16 = 4) and returns 0 to dyld. The code is the same `codegen()` output as the ELF and the JIT.

Apple silicon runs no unsigned code. The file therefore carries an ad-hoc signature: a SuperBlob with one CodeDirectory (version 0x20400, flags adhoc | linker-signed, SHA-256 of each 16 KB page, exec segment = `__TEXT`, main binary). This is the form ld64 writes. SHA-256 is in-tree.

### How it was checked without a Mac (2026-12-13, sandbox Xeon)

- `make macos` (zig 0.14.1, `zig cc -target aarch64-macos`, which ships the Darwin headers and libSystem stubs) compiles and links `build/pure-macos`, a real `Mach-O 64-bit arm64 executable`, with implicit declarations as errors. The four `tests/*-check.c` drivers link too.
- The signer re-signs a zig-linked arm64 binary to exactly ld's signature, byte for byte. Its SHA-256 matches `sha256sum`.
- `llvm-objdump --macho --private-headers` parses the Mach-O from `pure build --target macos`. The disassembly of `main` was read through.
- The macOS table addresses (`0x10_0000_0000`) were exercised by an aarch64 Linux build with the `__APPLE__` address block forced on, under qemu-aarch64. The tests of basics, records, sums, data, inline, db, and csv with lib/ all pass. A Mac-hosted `pure build` gets a 4 GB `__PAGEZERO` and maps its tables at `0x10_0000_0000`.
- On Linux, nothing changed in behaviour: the ELF for `send-points` is byte-identical to the previous build's. `tests/macos-smoke.sh` passes on x86-64 Linux, including serve with 2 workers, the database across a restart, and backup.

## Confirming on the M2 (one session)

Prerequisites: Xcode Command Line Tools (`xcode-select --install`; brings clang, make, git, `codesign`) and cmake (`brew install cmake`), which builds AWS-LC, the vetted crypto library, once on the first `make` (`docs/foreign.md`). Z3 is optional, because every claim in the repository is answered by the own solver (`brew install z3` only for the fallback).

```bash
git clone https://github.com/d12/pure && cd pure     # or: git pull
make                                                  # clang, native arm64: build/pure
sh tests/macos-smoke.sh                               # ~1 min with SKIP_HEAVY=1; the 1M-key db checks take longer
```

The script prints `PASS`/`FAIL` per step and exits with the number of failures. Its steps, in order:

1. `make`, and `file build/pure` says arm64.
2. `pure test` on basics (JIT through `MAP_JIT`), then again so code comes from the pack (copied into the `MAP_JIT` region).
3. Tests of data, records, sums, inline, db, fixture, `lib/bytes.pure` and csv (with `lib/`).
4. `pure prove` on basics and records (own solver, in-process).
5. `pure session examples/basics.pure examples/basics.edits` (the edit loop, with its full-rerun soundness check).
6. `pure run examples/basics.pure send-points 2 1` = 350.
7. `pure build examples/basics.pure send-points -o OUT`. Then `OUT 2 1` = 350, `OUT -3 2` agrees with `pure run`, and `codesign -v -v OUT` accepts the signature.
8. `pure serve lib/bytes.pure framework/http.pure framework/examples/web.pure main --frame http.framer --workers 2` answers on kqueue.
9. `pure serve examples/db.pure http --workers 2 --db DIR`: two POSTs through the process-shared mutex and `F_FULLFSYNC`. Then a restart that replays the commits and continues at id 3.
10. `pure backup export`, `verify` and `restore` of that database.
11. `make blake3-check`, then (unless `SKIP_HEAVY=1`) `make dbfile-check` and `make dbstore-check` (kill -9 crash recovery, concurrent workers).

### If a step fails

| Symptom | Likely cause | What to look at |
|---|---|---|
| `cannot map the slot tables` | no free 64 GB step below 64 TB (first M2 run, 2026-12-13: plain `mmap` treated `0x10_0000_0000` as a hint and moved, which `runtime_init` now avoids by probing) | `vmmap <pid>` of a stopped `build/pure`. |
| `mmap code (MAP_JIT)`, or SIGBUS/SIGKILL on the first test | `MAP_JIT` refused (a hardened runtime without the `com.apple.security.cs.allow-jit` entitlement) | The clang build is ad-hoc signed without the hardened runtime, so this should not happen. Check with `codesign -d -v build/pure`. |
| `process-shared mutexes unsupported` | `pthread_mutexattr_setpshared` refused | `src/dbstore.c`, `dbstore_open`: the `--workers N --db` path needs another lock (e.g. `os_unfair_lock` does not cross processes; a futex-like `__ulock` or a pipe token would). |
| The built executable dies with `Killed: 9` | the kernel (AMFI) rejected the signature or the layout | `codesign -v -v OUT`; `log show --last 1m --predicate 'process == "kernel"' \| grep -i -e amfi -e "code sign"`. Re-sign with Apple's tool (`codesign -s - -f OUT`) and run again. If that runs, the bug is in `cs_sign`; if not, it is in the load commands (`src/macho.c`). |
| The built executable dies with `Trace/BPT trap` before printing | its `mmap` of the tables returned another address | the same as the first row, for the built program |
| db checks are slow | `F_FULLFSYNC` costs milliseconds per commit on Apple SSDs, where Linux `fdatasync` costs about 40 µs | Expected: this is real durability. Measure and record it in `docs/db.md`. |

## Results on the M2 (2026-12-13, macOS 26, Apple clang 21.0)

All 26 steps pass, after two fixes from the first run:
- The first run failed with `mmap slots` everywhere: something on macOS 26 occupies `0x10_0000_0000`, and `mmap` without `MAP_FIXED` treated the address as a hint and moved. The tables are now probed with `mach_vm_allocate(VM_FLAGS_FIXED)` (PR #70).
- `dbstore-check` failed its scrub check in its first two rounds. That was a test artifact: with `F_FULLFSYNC`, the writer could be killed before it wrote any record, which left nothing to flip. Rounds with nothing to flip are now skipped.

Durability costs much more on macOS. In `dbstore-check`, with 4 workers doing durable read-modify-write commits:

| Machine | Sync call | Time per sync | Commits/s |
|---|---|---|---|
| M2 | `F_FULLFSYNC` | 4.3 ms | 438 |
| Sandbox Xeon | `fdatasync` | 68 µs | 18,065 |

Group commit only averages 2 commits per sync at this rate. The M2 is a development machine, so this is acceptable. Production on Graviton uses `fdatasync`.
