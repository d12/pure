# Build and check the native prototype. `make check` is the gate every change must pass.
CC       ?= gcc
CFLAGS   ?= -O2 -w
# One translation unit (src/pure.c includes the rest), so GCC would optimise it on one core: -flto splits the -O2 back
# end over every core (link-time partitions of the same unit).  build/pure 24 s -> 10 s on the 4-core sandbox, the
# same code speed (docs/agent-loop.md).  Clang (macOS) builds as before.
# Position independent whatever the compiler's default (Amazon Linux's gcc is not): a program at a fixed address has its heap
# started at random within 1 GB of it, where it sometimes covers the slot tables' fixed address (SLOTS_P), and pure can't start.
PIE_Linux := -fPIE -pie
PIE      := $(PIE_$(shell uname -s))
LTO      ?= $(if $(shell $(CC) --version 2>/dev/null | grep -i 'free software foundation'),-flto=auto)
NPROC    := $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1)
# the three binaries build at once: `make` alone is parallel
MAKEFLAGS += -j$(NPROC)
A64CC    ?= aarch64-linux-gnu-gcc
PURE      := build/pure
SRCS     := $(wildcard src/*.c)
# Cached machine code is keyed by this: a compiler whose sources differ never reuses another's code.
BUILD_ID := $(shell cat $(SRCS) tools/aws-lc.sh | cksum | cut -d' ' -f1)
# Proof verdicts are keyed by this instead: every source but those that only serve, store, ship or print, whose code no
# proof and no sampled run of a claim can enter.  A new file counts until it is listed here.
PROVE_NO := $(addprefix src/,$(addsuffix .c,host hostops hostlog live limit reload client dbnet dbstore backup migrate query changes calls cli blob sign tls foreign_tls elf macho wasm fmt lsp map drivers dap debug))
PROVE_ID := $(shell cat $(filter-out $(PROVE_NO),$(SRCS)) tools/aws-lc.sh | cksum | cut -d' ' -f1)
IDS      := -DPURE_BUILD_ID=$(BUILD_ID)ULL -DPURE_PROVE_ID=$(PROVE_ID)ULL
# AWS-LC, the vetted crypto and TLS behind src/foreign.c (docs/foreign.md): fetched once at the pinned version and
# hash in tools/aws-lc.sh, built into build/aws-lc/TARGET (cmake; about 25 s).  -DPURE_OWN_CRYPTO builds without it.
FX        = build/aws-lc/$(1)
FX_FLAGS  = -I$(call FX,$(1))/include
LD_GC_Linux  := -Wl,--gc-sections
LD_GC_Darwin := -Wl,-dead_strip
FX_GC_host   := $(LD_GC_$(shell uname -s))
FX_GC_a64    := $(LD_GC_Linux)
FX_GC_macos  := $(LD_GC_Darwin)
FX_LIBS   = $(call FX,$(1))/libssl.a $(call FX,$(1))/libcrypto.a -lpthread -lm $(FX_GC_$(1))
build/aws-lc/%/libcrypto.a: tools/aws-lc.sh
	tools/aws-lc.sh $* build/aws-lc/$*
# lib/*.pure is the standard library; each library file stands alone.  An example whose first line is
# "; load: FILES" is loaded together with those files (one store, names global).
EXAMPLES := $(wildcard lib/*.pure) $(wildcard framework/*.pure) $(wildcard examples/*.pure) $(wildcard examples/app/*.pure) $(wildcard examples/demo/*.pure) $(wildcard framework/examples/*.pure)
LOADS     = $$(sed -n '1s/^; load: //p' $$f)

.PHONY: all build-id warm perf draw draw-aws test prove app-feed app-draw check wasm-check wasm-fuzz arm64 macos blake3-check brotli-check tls-check foreign-check db-check dbfile-check backup-check dbstore-check asan fuzz verify clean

all: $(PURE) build/pure-rt build/pure-rt-lite $(if $(filter Linux,$(shell uname -s)),build/deptrace.so)
# the id tools/warm.py matches a CI build by (docs/ci-cache.md)
build-id:
	@echo $(BUILD_ID)
# a fresh container: the compiler, AWS-LC and main's test and proof results from CI (tools/warm.py), then make
warm:
	python3 tools/warm.py restore
	$(MAKE) all

# Performance regression guard: instruction counts against bench/perf-baseline.json (tools/perf.py, docs/perf.md; valgrind)
perf: all
	python3 tools/perf.py

# What browser checks read, for tools/verify.py's selection (LD_PRELOAD, Linux only; docs/agent-loop.md)
build/deptrace.so: tools/deptrace.c
	@mkdir -p build
	$(CC) -O2 -shared -fPIC -o $@ tools/deptrace.c -ldl

$(PURE): $(SRCS) build/aws-lc/host/libcrypto.a
	@mkdir -p build
	+$(CC) $(CFLAGS) $(PIE) $(LTO) -Werror=implicit-function-declaration $(call FX_FLAGS,host) $(IDS) -o $@ src/pure.c $(call FX_LIBS,host)

# The runtime alone, for programs pure build compiles (src/cli.c, image_write): the same source with PURE_RT, so
# main only runs an appended image, and the linker drops the reader, compiler and prover it no longer reaches.
RT_FLAGS = -DPURE_RT -ffunction-sections -fdata-sections
build/pure-rt: $(SRCS) build/aws-lc/host/libcrypto.a
	@mkdir -p build
	+$(CC) $(CFLAGS) $(PIE) $(LTO) $(RT_FLAGS) $(call FX_FLAGS,host) $(IDS) -o $@ src/pure.c $(call FX_LIBS,host) $(LD_GC_$(shell uname -s)) -s
# and without AWS-LC, for programs that reach no crypto primitive and no fetch (it refuses any other image)
build/pure-rt-lite: $(SRCS)
	@mkdir -p build
	+$(CC) $(CFLAGS) $(PIE) $(LTO) $(RT_FLAGS) -DPURE_RT_LITE -DPURE_OWN_CRYPTO $(IDS) -o $@ src/pure.c -lpthread -lm $(LD_GC_$(shell uname -s)) -s

# Run every example's tests natively.
# Pure Draw on this machine: server, database (build/draw-db) and live rooms at http://localhost:$(PORT)/
PORT ?= 8080
draw: $(PURE)
	sh apps/excalidraw/run.sh $(PORT)

# Pure Draw on AWS (apps/excalidraw/DEPLOY.md): provisions what is missing, then installs or updates; safe to rerun.
# Options: make draw-aws ARGS="--domain draw.example.com --region eu-west-1"
draw-aws: $(PURE)
	$(PURE) run lib/bytes.pure lib/json.pure lib/sys.pure apps/excalidraw/deploy/aws.pure dp.main $(ARGS)

test: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) test $(LOADS) $$f; done

# Every example's tests natively and in WebAssembly (src/wasm.c) under node: results must agree word for word.
# Tests that reach a primitive with no Wasm version (database, crypto, blobs) trap there and are counted apart.
wasm-check: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) wasm-check $(LOADS) $$f 2>/dev/null; done

# Random well-typed programs, natively and in Wasm, results compared (tools/wasmfuzz.py; SEED=N for another batch).
wasm-fuzz: $(PURE)
	python3 tools/wasmfuzz.py --files 200 --tests 40 --seed $${SEED:-1}

# Run proofs (own solver; z3 on PATH is only a fallback for queries it leaves unknown). Claims named bounded-* may be proved only up to the
# unrolling bound (loops over lengths need induction). Claims named wrong-* are expected to be
# refuted; every other claim must be proved.
# Proof-time sentinels (tests/proof-budget.sh): claims that once went from seconds to hours unnoticed, under budgets.
proof-budget: $(PURE)
	sh tests/proof-budget.sh

prove: $(PURE)
	@PURE=$(PURE) sh tests/prove-check.sh $(EXAMPLES)

# The example apps' suites, as CI runs them (.github/workflows/ci.yml): every test of the app and of what it loads,
# and Pure Draw's claims.  (The feed app's claims take minutes cold; make prove has them.)
app-feed: $(PURE)
	@f=examples/app/feed.pure; $(PURE) test $(LOADS) $$f
app-draw: $(PURE)
	@f=apps/excalidraw/test.pure; $(PURE) test $(LOADS) $$f && PURE=$(PURE) sh tests/prove-check.sh $$f

check: test prove

# ARM64 build, for running under qemu-aarch64 on x86-64 hosts.
arm64: build/aws-lc/a64/libcrypto.a
	@mkdir -p build
	$(A64CC) $(CFLAGS) $(call FX_FLAGS,a64) $(IDS) -fPIE -static-pie -o build/pure-a64 src/pure.c $(call FX_LIBS,a64)
	$(A64CC) $(CFLAGS) $(RT_FLAGS) $(call FX_FLAGS,a64) $(IDS) -fPIE -static-pie -s -o build/pure-a64-rt src/pure.c $(call FX_LIBS,a64)
	$(A64CC) $(CFLAGS) $(RT_FLAGS) -DPURE_RT_LITE -DPURE_OWN_CRYPTO $(IDS) -fPIE -static-pie -s -o build/pure-a64-rt-lite src/pure.c -lpthread -lm -Wl,--gc-sections

# macOS (Apple silicon) from Linux: zig cc carries the Darwin headers and libSystem stubs, so this compiles
# and links the real port (src/os.c, the MAP_JIT path) without a Mac.  It cannot run here: docs/macos.md.
ZIG ?= zig
macos: build/aws-lc/macos/libcrypto.a
	@mkdir -p build
	$(ZIG) cc -target aarch64-macos -O2 -w -Werror=implicit-function-declaration $(call FX_FLAGS,macos) $(IDS) -o build/pure-macos src/pure.c $(call FX_LIBS,macos)

# src/blake3.c against the official test vectors.
blake3-check:
	@mkdir -p build
	$(CC) -O2 -o build/blake3-check tests/blake3-check.c && build/blake3-check < tests/blake3-vectors.txt

clean:
	rm -f build/pure build/pure-a64 build/blake3-check build/pure-asan build/fuzz

# src/crypto.c, src/tls.c, src/sign.c against published vectors (SHA-2, HMAC, HKDF, AES-GCM, X25519, SigV4);
# tests/tls-interop.sh runs the TLS 1.3 client against OpenSSL servers with RSA and ECDSA chains.
tls-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) -O2 -w $(call FX_FLAGS,host) -o build/tls-check tests/tls-check.c $(call FX_LIBS,host) && build/tls-check && PURE_CRYPTO=own build/tls-check && PURE_CRYPTO=check build/tls-check && tests/tls-interop.sh

# src/brotli.c against Google's decoder (pip install brotli), optimised and under ASan/UBSan (docs/compression.md).
brotli-check:
	python3 tests/brotli-check.py 300 src/codegen.c docs/design.md

# src/foreign.c: Wycheproof vectors (pinned, fetched once) on AWS-LC and on the in-tree oracle (docs/foreign.md).
foreign-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	tests/foreign-check.sh

# src/db.c on 1M keys: put/get/delete/range against a reference, with timings.
db-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) -O2 -w $(call FX_FLAGS,host) -o build/db-check tests/db-check.c $(call FX_LIBS,host) && build/db-check

# src/dbfile.c: durable commits of 1M keys, reopen in place, crash recovery on every torn prefix, db_diff.
dbfile-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) -O2 -w $(call FX_FLAGS,host) -o build/dbfile-check tests/dbfile-check.c $(call FX_LIBS,host) && build/dbfile-check

# src/backup.c: full + incremental backups of a 1M-key log, restore of every chain prefix against the log, damage refused.
backup-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) -O2 -w $(call FX_FLAGS,host) -o build/backup-check tests/backup-check.c $(call FX_LIBS,host) && build/backup-check

# src/dbstore.c: kill -9 crash recovery against a reference, torn and corrupted copies, concurrent workers.
dbstore-check: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) -O2 -w $(call FX_FLAGS,host) -o build/dbstore-check tests/dbstore-check.c $(call FX_LIBS,host) && build/dbstore-check

# ASan + UBSan build of the compiler/runtime, for running the tests you touch when changing parsers,
# recovery, the allocator or the arenas: build/pure-asan test FILES.  (ASan does not see inside Pure's own
# mmapped arenas, heap, node log or code region.)
SAN := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize=alignment
asan: build/aws-lc/host/libcrypto.a
	@mkdir -p build
	$(CC) $(SAN) -w $(call FX_FLAGS,host) $(IDS) -o build/pure-asan src/pure.c $(call FX_LIBS,host)

# Coverage-guided fuzzing (tests/fuzz.c, in-tree, no libFuzzer) of everything that reads bytes Pure did not
# write: HTTP requests, node-log and dbstore recovery, backup restore.  FUZZ_SECS per target; inputs that
# trigger a sanitizer report are saved under build/ with a replay command.
FUZZ_SECS ?= 60
FUZZ_TARGETS ?= http dbfile dbstore backup
build/fuzz: tests/fuzz.c tests/fuzz-cov.c $(SRCS)
	@mkdir -p build
	$(CC) $(SAN) -w -fsanitize-coverage=trace-pc -DPURE_OWN_CRYPTO $(IDS) -c -o build/fuzz.o tests/fuzz.c
	$(CC) $(SAN) -c -o build/fuzz-cov.o tests/fuzz-cov.c
	$(CC) $(SAN) -o $@ build/fuzz.o build/fuzz-cov.o
fuzz: build/fuzz
	@st=0; for t in $(FUZZ_TARGETS); do build/fuzz $$t $(FUZZ_SECS) build || st=1; done; exit $$st

# Bounded memory-safety proofs of the shipped C with CBMC (apt-get install cbmc; docs/verify.md).  Each
# harness in tests/verify/ includes src/pure.c unchanged.  CBMC_SOLVER=--z3 proves the same on Z3.
verify:
	@tests/verify/run.sh
