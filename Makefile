# Build and check the native prototype. `make check` is the gate every change must pass.
CC       ?= gcc
CFLAGS   ?= -O2 -w
A64CC    ?= aarch64-linux-gnu-gcc
PURE      := build/pure
SRCS     := src/pure.c src/drivers.c
EXAMPLES := $(wildcard examples/*.pure)

.PHONY: all test prove check arm64 clean

all: $(PURE)

$(PURE): $(SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ src/pure.c

# Run every example's tests natively.
test: $(PURE)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(PURE) test $$f; done

# Run proofs (needs z3 on PATH). Claims named wrong-* are expected to be
# refuted; every other claim must be proved.
prove: $(PURE)
	@command -v z3 >/dev/null || { echo "z3 not on PATH (pip install z3-solver)"; exit 1; }
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; \
	  out=$$($(PURE) prove $$f || true); echo "$$out"; \
	  if echo "$$out" | grep -v '^wrong-' | grep -qv ' proved '; then echo "unexpected proof result in $$f"; exit 1; fi; \
	  if echo "$$out" | grep '^wrong-' | grep -qv ' REFUTED '; then echo "a wrong-* claim was not refuted in $$f"; exit 1; fi; \
	done

check: test prove

# ARM64 build, for running under qemu-aarch64 on x86-64 hosts.
arm64:
	@mkdir -p build
	$(A64CC) $(CFLAGS) -static -o build/pure-a64 src/pure.c

clean:
	rm -f build/pure build/pure-a64
