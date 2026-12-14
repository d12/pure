# Floating point

Pure has one floating-point type, `float`: an IEEE 754 double in a 64-bit word. It is a type of its own, so the type check keeps floats and ints apart (`(+ 1.5 2.0)` is an error; use `f+`), and so are its operations. They are primitives, and `lib/float.pure` adds helpers.

## The language

| Form | Meaning |
|---|---|
| `1.5`, `-2.0e-3`, `1e10` | float literals: a point or an exponent, digits on both sides of the point; read with `strtod` (correctly rounded) |
| `(f+ a b)` `(f- a b)` `(f* a b)` `(f/ a b)` | IEEE arithmetic, round to nearest even; `(f/ 1.0 0.0)` is infinity, `(f/ 0.0 0.0)` NaN |
| `(fneg a)` `(fabs a)` `(fsqrt a)` `(fmin a b)` `(fmax a b)` | `fmin`/`fmax` ignore a NaN operand (IEEE minNum/maxNum) |
| `(ffloor a)` `(fceil a)` `(ftrunc a)` `(fround a)` | `fround` rounds half away from zero, as Ruby and C do |
| `(f< a b)` `(f<= a b)` `(f== a b)` `(fnan a)` | ints, 1 or 0; NaN is unequal to everything, itself included |
| `(fsin a)` `(fcos a)` `(ftan a)` `(fatan a)` `(fatan2 y x)` `(fexp a)` `(flog a)` `(fpow x y)` | elementary functions, below |
| `(int->f n)` `(f->int a)` | `f->int` truncates toward zero, saturates at the int range, NaN is 0 |
| `(f->bits a)` `(bits->f n)` | the IEEE bits as an int and back (hashing, storing in a db, codecs) |
| `(f->bytes a)` `(bytes->f s default)` | Ruby's `Float#to_s` (shortest digits that read back exactly; `1.0`, `0.0001`, `1.0e+16`, `1.0e-05`, `NaN`, `Infinity`; Ryu's shortest digits (`ry_short` in `src/float.c`), with the digit-by-digit search kept for powers of two, whose rounding interval is lopsided: 59 ns per call, was 3.7 µs; equal to the search on 4M doubles); parsing a float literal or an integer, else `default` |
| `(zero float)` | `0.0` |

`pure run FILE F ARGS` takes float arguments as decimal text and prints float results as `f->bytes` does.

## Determinism

The same program gives the same bits on x86-64, ARM64 (Graviton, the M2) and under any C compiler that builds Pure:

- Arithmetic, `fsqrt`, the roundings, conversions and `strtod` are exact or correctly rounded by IEEE 754, so every conforming machine agrees.
- The C that implements the float primitives is compiled without contraction (`fp-contract=off`: gcc and clang would otherwise fuse `a*b + c` into one fma on ARM64, which rounds once instead of twice).
- The elementary functions do not call libm, whose last bits differ between glibc, macOS and musl. `src/float.c` implements them from fdlibm's algorithms and coefficients with IEEE operations only. Measured against glibc on 2,000,000 random inputs per range (sandbox Xeon):

| Function | Range | Max error |
|---|---|---|
| `fexp` | [-700, 700] | 1 ulp |
| `flog` | [1e-300, 1e300] | 1 ulp |
| `fsin`, `fcos` | [-10, 10], [-1e6, 1e6], [1e8, 1e12], [1e200, 1e300] | 1 ulp |
| `ftan` | [-3, 3] | 2 ulp |
| `fatan`, `fatan2` | [-10, 10] | 1 ulp |
| `fpow` | x in [0, 100], y = 2.7 | 1 ulp |
| `fpow` | integer y, \|y\| <= 64 | 2 ulp (exact squaring) |

  Trigonometric argument reduction is two-part Cody-Waite below 2^20 and Payne-Hanek above, with 1344 bits of 2/pi (computed by Machin's formula at 500 digits, checked against fdlibm's table), so accuracy holds up to 1e308. `fpow` carries `log x` and `y log x` in double-double; `(fpow x 0.5)` is `fsqrt`.

- A NaN result is always the canonical quiet NaN `0x7FF8000000000000`. IEEE fixes when a result is NaN, but not its sign or payload: `(f/ 0.0 0.0)` is `0xFFF8...` on x86-64 and `0x7FF8...` on ARM64. `bits->f` keeps the bits it is given, and any operation on them gives the canonical NaN.
- A hash of 2.7 million results (`exp`, `log`, `sin`, `cos`, `tan`, `atan`, `atan2`, `pow` on pseudo-random inputs) is identical under gcc on x86-64, clang on x86-64 and gcc on ARM64 (qemu).

## Proofs, tests, speed

- In proofs the float primitives are uninterpreted functions of their inputs' bits, which is sound because they are deterministic. Claims that need IEEE reasoning (commutativity of `f+`, say) answer `unknown`. Claims about the ints and structure around floats are unaffected.
- Tests and selection treat them like any primitive.
- Each float operation is a call into C (a few ns), not an inline instruction. Inlining `f+`, `f*` and the compares into the code generators is a possible next step.
- In WebAssembly (`docs/frontend-wasm.md`) the exact operations are Wasm's `f64` instructions, with `fmin`, `fmax`, `fround` and `f->int` built to match. The elementary functions and the text conversions are their Pure versions in `lib/fm.pure`, which give the C's bits. `pure wasm` loads that file when needed (beside the binary, or from `$PURE_LIB`). `pure test lib/fm.pure` checks it against the primitives, and `pure wasm-check lib/bytes.pure lib/fm.pure` checks Wasm against native.

## lib/float.pure

`float.pi`, `float.e`, `float.inf`, `float.nan`, `float.gt`, `float.ge`, `float.finite`, `float.sign`, `float.clamp`, `float.rad`, `float.deg`, `float.asin`, `float.acos`, `float.log10`, `float.log2`, `float.hypot` (no overflow), `float.round-to` (decimal places), `float.sum` (Kahan), `float.mean`, `float.km` (great-circle distance), `float.json` (a JSON number, null for NaN and infinities), `float.js` (JavaScript's digits where its notation agrees with Ruby's), `float.fixed x places` and `float.sci x places` (C's and Python's `%.Nf` and `%.Ne`: the exact binary value rounded half to even, so `(float.fixed 2.675 2)` is `"2.67"`; `nan`, `inf`, `-0.00` as they print them; equal to Python's `format` on 6,125 random and edge cases, places up to 1100). It loads `lib/fm.pure` (`; load: lib/bytes.pure lib/fm.pure lib/float.pure`), whose exact decimal digits it rounds. Exact decimals for money stay in `lib/decimal.pure`.
