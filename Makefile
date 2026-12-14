# Build and check the native prototype. `make check` is the gate every change must pass.
CC       ?= gcc
CFLAGS   ?= -O2 -w
A64CC    ?= aarch64-linux-gnu-gcc
PURE      := build/pure
SRCS     := $(wildcard src/*.c)
# Cached machine code is keyed by this: a compiler whose sources differ never reuses another's code.
BUILD_ID := $(shell cat $(SRCS) | cksum | cut -d' ' -f1)
# lib/*.pure is the standard library; each library file stands alone.  An example whose first line is
# "; load: FILES" is loaded together with those files (one store, names global).
EXAMPLES := $(wildcard lib/*.pure) $(wildcard framework/*.pure) $(wildcard examples/*.pure) $(wildcard examples/app/*.pure) $(wildcard framework/examples/*.pure) apps/crux/test.pure
LOADS     = $$(sed -n '1s/^; load: //p' $$f)

.PHONY: all test prove check wasm-check arm64 macos blake3-check tls-check db-check dbfile-check backup-check dbstore-check asan fuzz verify clean

all: $(PURE)

$(PURE): $(SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) -DPURE_BUILD_ID=$(BUILD_ID)ULL -o $@ src/pure.c

# Run every example's tests natively.
test: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) test $(LOADS) $$f; done

# Every example's tests natively and in WebAssembly (src/wasm.c) under node: results must agree word for word.
# Tests that reach a primitive with no Wasm version (database, crypto, blobs) trap there and are counted apart.
wasm-check: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) wasm-check $(LOADS) $$f 2>/dev/null; done

# Run proofs (own solver; z3 on PATH is only a fallback for queries it leaves unknown). Claims named bounded-* may be proved only up to the
# unrolling bound (loops over lengths need induction). Claims named wrong-* are expected to be
# refuted; every other claim must be proved.
prove: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; \
	  out=$$($(PURE) prove $(LOADS) $$f || true); echo "$$out"; \
	  if echo "$$out" | grep -v '^wrong-' | grep -v '^bounded-' | grep -qv ' proved '; then echo "unexpected proof result in $$f"; exit 1; fi; \
	  if echo "$$out" | grep '^bounded-' | grep -qv ' bounded \| proved '; then echo "a bounded-* claim was neither proved nor bounded in $$f"; exit 1; fi; \
	  if echo "$$out" | grep '^wrong-' | grep -qv ' REFUTED '; then echo "a wrong-* claim was not refuted in $$f"; exit 1; fi; \
	done

check: test prove

# ARM64 build, for running under qemu-aarch64 on x86-64 hosts.
arm64:
	@mkdir -p build
	$(A64CC) $(CFLAGS) -DPURE_BUILD_ID=$(BUILD_ID)ULL -static -o build/pure-a64 src/pure.c

# macOS (Apple silicon) from Linux: zig cc carries the Darwin headers and libSystem stubs, so this compiles
# and links the real port (src/os.c, the MAP_JIT path) without a Mac.  It cannot run here: docs/macos.md.
ZIG ?= zig
macos:
	@mkdir -p build
	$(ZIG) cc -target aarch64-macos -O2 -w -Werror=implicit-function-declaration -DPURE_BUILD_ID=$(BUILD_ID)ULL -o build/pure-macos src/pure.c

# src/blake3.c against the official test vectors.
blake3-check:
	@mkdir -p build
	$(CC) -O2 -o build/blake3-check tests/blake3-check.c && build/blake3-check < tests/blake3-vectors.txt

clean:
	rm -f build/pure build/pure-a64 build/blake3-check build/pure-asan build/fuzz

# src/crypto.c, src/tls.c, src/sign.c against published vectors (SHA-2, HMAC, HKDF, AES-GCM, X25519, SigV4);
# tests/tls-interop.sh runs the TLS 1.3 client against OpenSSL servers with RSA and ECDSA chains.
tls-check:
	@mkdir -p build
	$(CC) -O2 -w -o build/tls-check tests/tls-check.c && build/tls-check && tests/tls-interop.sh

# src/db.c on 1M keys: put/get/delete/range against a reference, with timings.
db-check:
	@mkdir -p build
	$(CC) -O2 -w -o build/db-check tests/db-check.c && build/db-check

# src/dbfile.c: durable commits of 1M keys, reopen in place, crash recovery on every torn prefix, db_diff.
dbfile-check:
	@mkdir -p build
	$(CC) -O2 -w -o build/dbfile-check tests/dbfile-check.c && build/dbfile-check

# src/backup.c: full + incremental backups of a 1M-key log, restore of every chain prefix against the log, damage refused.
backup-check:
	@mkdir -p build
	$(CC) -O2 -w -o build/backup-check tests/backup-check.c && build/backup-check

# src/dbstore.c: kill -9 crash recovery against a reference, torn and corrupted copies, concurrent workers.
dbstore-check:
	@mkdir -p build
	$(CC) -O2 -w -o build/dbstore-check tests/dbstore-check.c && build/dbstore-check

# ASan + UBSan build of the compiler/runtime, for running the tests you touch when changing parsers,
# recovery, the allocator or the arenas: build/pure-asan test FILES.  (ASan does not see inside Pure's own
# mmapped arenas, heap, node log or code region.)
SAN := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize=alignment
asan:
	@mkdir -p build
	$(CC) $(SAN) -w -DPURE_BUILD_ID=$(BUILD_ID)ULL -o build/pure-asan src/pure.c

# Coverage-guided fuzzing (tests/fuzz.c, in-tree, no libFuzzer) of everything that reads bytes Pure did not
# write: HTTP requests, node-log and dbstore recovery, backup restore.  FUZZ_SECS per target; inputs that
# trigger a sanitizer report are saved under build/ with a replay command.
FUZZ_SECS ?= 60
FUZZ_TARGETS ?= http dbfile dbstore backup
build/fuzz: tests/fuzz.c tests/fuzz-cov.c $(SRCS)
	@mkdir -p build
	$(CC) $(SAN) -w -fsanitize-coverage=trace-pc -DPURE_BUILD_ID=$(BUILD_ID)ULL -c -o build/fuzz.o tests/fuzz.c
	$(CC) $(SAN) -c -o build/fuzz-cov.o tests/fuzz-cov.c
	$(CC) $(SAN) -o $@ build/fuzz.o build/fuzz-cov.o
fuzz: build/fuzz
	@st=0; for t in $(FUZZ_TARGETS); do build/fuzz $$t $(FUZZ_SECS) build || st=1; done; exit $$st

# Bounded memory-safety proofs of the shipped C with CBMC (apt-get install cbmc; docs/verify.md).  Each
# harness in tests/verify/ includes src/pure.c unchanged.  CBMC_SOLVER=--z3 proves the same on Z3.
verify:
	@tests/verify/run.sh
