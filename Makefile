# Build and check the native prototype. `make check` is the gate every change must pass.
CC       ?= gcc
CFLAGS   ?= -O2 -w
A64CC    ?= aarch64-linux-gnu-gcc
KXC      := build/kxc
SRCS     := src/kxc.c src/drivers.c
EXAMPLES := $(wildcard examples/*.kx)

.PHONY: all test prove check arm64 clean

all: $(KXC)

$(KXC): $(SRCS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ src/kxc.c

# Run every example's tests natively.
test: $(KXC)
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; $(KXC) test $$f; done

# Run proofs (needs z3 on PATH). Claims named wrong-* are expected to be
# refuted; every other claim must be proved.
prove: $(KXC)
	@command -v z3 >/dev/null || { echo "z3 not on PATH (pip install z3-solver)"; exit 1; }
	@set -e; for f in $(EXAMPLES); do echo "== $$f"; \
	  out=$$($(KXC) prove $$f || true); echo "$$out"; \
	  if echo "$$out" | grep -v '^wrong-' | grep -qv ' proved '; then echo "unexpected proof result in $$f"; exit 1; fi; \
	  if echo "$$out" | grep '^wrong-' | grep -qv ' REFUTED '; then echo "a wrong-* claim was not refuted in $$f"; exit 1; fi; \
	done

check: test prove

# ARM64 build, for running under qemu-aarch64 on x86-64 hosts.
arm64:
	@mkdir -p build
	$(A64CC) $(CFLAGS) -static -o build/kxc-a64 src/kxc.c

clean:
	rm -f build/kxc build/kxc-a64
