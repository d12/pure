# Benchmarks

Results, machine and analysis are in `docs/design.md` under "Benchmarks". Everything builds into `build/bench/`.

```bash
bench/run.sh [RUBY]     # speed table; RUBY should be built with YJIT (default: ruby on PATH)
bench/size.sh           # code size of the kernels: Pure vs gcc .text, x86-64 and ARM64
python3 bench/gen_scale.py build/bench/scale.pure build/bench/scale.edits   # 100k defs, 6k tests, 200 edits
python3 bench/gen_scale.py build/bench/scale2.pure build/bench/scale2.edits 100000 6000 200 10 0.3 0.05   # 30% refactor edits, 5% heavy tests
build/pure session build/bench/scale2.pure build/bench/scale2.edits --no-check [--no-prove | --prove-always]   # proof cost model
gcc -O2 -w -o build/bench/scale bench/scale.c && build/bench/scale build/bench/scale.pure build/bench/scale.edits
bench/bytes.sh [PURE...]   # byte workloads (JSON, HTML escaping, concatenation, format-int, HTTP parse/render): ns per op
python3 bench/fuzz.py REF NEW [FIRST [COUNT [deep|affine]]]   # differential codegen fuzz: two compilers must agree
                                                              # affine: loops reading a[i +- c] under guards (versioning, splits, copies)
```

Before changing `src/codegen.c`, keep a build of main (e.g. `cp build/pure /tmp/pure-ref`) and run the fuzzer against it
on x86-64 and, with `make arm64`, as `"qemu-aarch64 build/pure-a64"`.

The sandbox's Ruby has no YJIT; build one with `./configure --prefix=/opt/ruby-3.3.6-yjit --enable-yjit` from the
ruby-3.3.6 tarball (needs rustc). `bench/kernels.pure` also holds tests: `build/pure test bench/kernels.pure`.

Profiling generated code: `PURE_PERFMAP=1` writes `/tmp/perf-PID.map` (perf's JIT convention), so `perf record -p PID` and
`perf report --sort sym` name Pure functions. `PURE_RUN_REPEAT=R pure run ...` calls the function R times, each from an empty
arena (warm pages, as a served request), and reports the total.
