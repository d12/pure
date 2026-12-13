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
EXAMPLES := $(wildcard lib/*.pure) $(wildcard examples/*.pure)
LOADS     = $$(sed -n '1s/^; load: //p' $$f)

.PHONY: all test prove check arm64 blake3-check db-check dbfile-check backup-check dbstore-check clean

all: $(PURE)

$(PURE): $(SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) -DPURE_BUILD_ID=$(BUILD_ID)ULL -o $@ src/pure.c

# Run every example's tests natively.
test: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) test $(LOADS) $$f; done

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

# src/blake3.c against the official test vectors.
blake3-check:
	@mkdir -p build
	$(CC) -O2 -o build/blake3-check tests/blake3-check.c && build/blake3-check < tests/blake3-vectors.txt

clean:
	rm -f build/pure build/pure-a64 build/blake3-check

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
