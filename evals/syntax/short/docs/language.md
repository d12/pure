# Pure for agents: the one-page reference

Read this before writing Pure. Pure is a small, total, expression-only language written as S-expressions: every form is
`(name parts...)`. No statements, no mutation, no recursion.

## 0. How to work: fewest tool calls

Every tool call is a round trip, and most of the cost of a build is calls spent looking things up one at a time and checking output by hand.

1. **Learn in one call.** Read this page whole with your file-reading tool.
2. **Do not read libraries.** The library card (section 6) is the API you need. Look up only a name the card lacks: `build/pure map lib/X.pure NAME...`.
3. **Write a whole function (or program) in one write.** Do not grow it piece by piece.
4. **Check with tests.** Put `test` items in the file for every worked example and error rule of the spec, and run `build/pure test FILE.pure`; a failing test prints the false subexpression and its operands.
5. **Read the error before you look anything up.** Errors give `file:line` and the likely repair.

## 1. Items

```
; load: lib/bytes.pure lib/text.pure          (first line: the library files this file needs)
(def add (a b) (+ a b))                       ; bare parameters are int; the result type defaults to int
(def greet ((name bytes) n) bytes (cat "hi " name "#" (bytes.format-int n)))
(def seven () 7)                              ; a constant is a 0-parameter def: (seven)
(rec pt (x int) (y int) (tag bytes))          ; immutable record, fields in order
(sum shape (circle (r int)) (rect (w int) (h int)) (dot))
(generic (T) (def first ((a (arr T)) (d T)) T (get a 0 d)))   ; call as (first<bytes> xs "")
(test add-works (== (add 2 3) 5))             ; passes iff the expression is nonzero (true)
(prove add-comm (a b) (== (add a b) (add b a)))   ; a claim: true for ALL inputs, proved by the solver
```

- Types: `int` (64-bit), `bytes` (a byte string; all text is bytes), `float`, `db` (persistent ordered map), `(arr T)`,
  a record or sum name, a generic instance `list.option<int>`. There is no bool: conditions are ints, true is nonzero.
  A function takes at most 6 parameters.
- Names: `a-z`, digits and `-`. Library functions have a module prefix: `bytes.find`, `json.quote`, `text.split`.
- All files load into one global namespace: defining a name twice is an error (tests too: prefix them, `t-...`).
- Comments: `;` to the end of the line.

## 2. Expressions

| Form | Meaning |
|---|---|
| `(let x v body)`, `(lets x v y w body)` | bindings (`lets`: several, in order) |
| `(if c a e)`, `(if c1 a c2 b ... else)` | the first arm whose condition is nonzero, else the last part (required) |
| `(+ a b c)` `(- a b)` `(* a b)` `(/ a b)` `(% a b)` `(neg x)` | int arithmetic, wrapping at 64 bits; `+ * min max band bor bxor` take 2 or more |
| `(== a b)` `(!= a b)` `(< a b)` `(<= a b)` `(> a b)` `(>= a b)` | int comparisons, giving 1 or 0 |
| `(and a b ...)` `(or a b ...)` `(not a)` | logical, short-circuit, giving 1 or 0 |
| `band bor bxor shl shr` | bitwise and shifts |
| `(f x y)`, `(bytes.find s p)` | a call |
| `(. x p)` | read field `x` of record value `p` |
| `(new pt 1 2 "a")` | build a record: every field, in declaration order |
| `(with pt p (x 5))` | a copy of `p` with some fields replaced |
| `(make shape circle 5)`, `(make shape dot)` | build a variant |
| `(case shape s (circle (r) ..) (rect (w h) ..) (dot () 0))` | exactly one arm per variant, fields bound by position |
| `(zero T)` | 0, `""`, an empty array, a record of zeros, or the first variant |
| `(for i lo hi acc init body)` | a loop is a fold: `acc` starts as `init`, each step's value is the next `acc`, the result is the last `acc` |
| `(while i lo hi acc init cond body)` | the same, stopping once `cond` is 0 (tested before each step) |
| `(arr n i body)` | an array of `n` elements, element `i` is `body` |
| `(bytes n i body)` | a byte string of `n` bytes, byte `i` is the low byte of `body` |
| `(flat n i piece)` | `n` byte-string pieces concatenated in one pass |
| `(cat a b c ...)` | byte strings concatenated |
| `"..."` | a bytes literal; escapes `\\ \" \n \t \r \0 \xHH` |

Built-in functions: `(len a)` (array or bytes length), `(get a i default)` (element `i`, or `default` when out of range),
`(bget s i default)` (byte `i` of a byte string as an int), `(set a i v)` and `(bset s i v)` (a copy with one element
replaced), `(bytes-same a b)`.

## 3. Semantics that bite

- **No recursion,** direct or mutual, and no unbounded loops, so every program terminates. Loops are `for ... fold` with explicit bounds.
- **Everything is immutable.** "Update" means building a new value: `(with pt p (x 5))`, `(set a i v)`.
- **Arithmetic is total.** `(/ x 0)` is 0, `(% x 0)` is x, `+` and `*` wrap at 64 bits, shift amounts are taken mod 64.
- **Reads are total.** `get` and `bget` return their default when the index is out of range.
- **Byte strings are compared with `(bytes.eq a b)`.** `==` is for ints only. `(bytes.compare a b)` gives -1/0/1.
- **No `bool`, no `char`, no `Option`.** A byte is an int (`(== (bget s 0 0) 45)` for `-`), a flag is 0/1, and "not found" is a value such as -1.
- **Fields starting with `_` are sealed:** only the record's own module may build it or read them.
- **Loops update in place only when every step ends in a `(new R ...)` or `set`.** For a loop over several variables, make
  them one record and end every branch of the body with `(new S a b (set (. out s) i v))` (every field);
  `(with S s ...)` on the loop's own accumulator copies its arrays every step.

## 4. Tests and claims

- `(test NAME expr)` must be closed: no inputs, no I/O. A failing test prints the false subexpression and its operands' values.
- `(prove NAME (params) expr)` must hold for every input. State an implication as `(or (not pre) post)`. A claim named
  `wrong-*` is meant to be false. The prover tries random samples first, so a false claim is refuted fast, with a counterexample.
- `build/pure test FILE.pure` runs the tests; `PURE_TEST_ONLY=t-a,t-b build/pure test FILE.pure` runs those name prefixes;
  `build/pure prove FILE.pure` the claims.

## 5. Loops in place of recursion

Design the algorithm as you would with mutable variables, then translate it mechanically.

| You would write | Write |
|---|---|
| `let mut s = 0; for i in 0..n { s += f(i); }` | `(for i 0 n s 0 (+ s (f i)))` |
| a loop with variables `cur`, `err`, `out[]` | `(for i 0 n s (new R cur err out) BODY)`: the variables are one record `R`; every branch of BODY ends in `(new R ...)` with each field's next value |
| `out[i] = v` inside that loop | `(set (. out s) i v)` as that field's next value: updated in place |
| `break` / return early | `(while i 0 n s START (not (. done s)) BODY)`, or keep a `done` field and return `s` unchanged once it is set |
| a recursive walk or parser | an explicit stack: an `(arr int)` field plus a depth field in the state; bound the loop by the input length |
| building a list of unknown length | compute its length first, then `(arr n i ...)`; or build an array of arrays and `sys.flatten` it. Appending in a loop copies the array each step |
| filter | `(sys.pick a (sys.where (arr (len a) i KEEP)))` |

```
(def digits-sum ((s bytes))
  (for i 0 (len s) acc 0
    (let c (bget s i 0)
      (if (and (>= c 48) (<= c 57)) (+ acc (- c 48)) acc))))
(def first-space ((s bytes))                            ; -1 if none
  (while i 0 (len s) k -1 (< k 0) (if (== (bget s i 0) 32) i k)))
(rec split-st (start int) (n int) (out (arr bytes)))     ; split at commas, in one loop with state
(def csv-simple ((s bytes)) (arr bytes)
  (lets n (+ (bytes.count-byte s 44) 1)
    st (for i 0 (+ (len s) 1) st (new split-st 0 0 (arr n j ""))
         (if (or (== i (len s)) (== (bget s i 0) 44))
           (new split-st (+ i 1) (+ (. n st) 1) (set (. out st) (. n st) (bytes.slice s (. start st) i)))
           st))
    (. out st)))
```

## 6. The library card

Every call below, with its parameters, result and edge cases. Module `X.` is in `lib/X.pure`; list the files you use on
the first line (`; load: lib/bytes.pure lib/text.pure lib/sys.pure lib/json.pure`).

```
; lines, fields, words
sys.lines (s) -> (arr bytes)                 ; without \n or \r\n
sys.split (s c) -> (arr bytes)              ; by byte c, empty fields kept: "a::b" -> [a "" b]; "" -> [""]
text.split (s sep) -> (arr bytes)           ; by a byte string
text.split-once (s sep side) -> bytes  ; side 0: before the first sep, 1: after it ("" if none)
sys.words (s) -> (arr bytes)                 ; runs of non-space bytes
; trim, find, compare
bytes.trim (s) text.trim-left (s) text.trim-right (s) -> bytes   ; ASCII whitespace
bytes.find (s p) -> int                 ; first index of p, or -1; text.find-from (s p from)
bytes.index-of-byte (s c) -> int        ; -1 if absent; bytes.count-byte (s c)
bytes.starts-with (s p) bytes.ends-with (s p) bytes.contains (s p) -> int
bytes.eq (a b) -> int                   ; bytes.compare (a b) -> -1/0/1 bytewise
bytes.slice (s from to) -> bytes       ; [from, to), clamped
text.replace (s old new) bytes.to-lower (s) bytes.to-upper (s) -> bytes
; numbers and layout
bytes.is-int (s) -> int                  ; [+-]?[0-9]+ ; text.all-digits (s): [0-9]+ only
bytes.parse-int (s) -> int               ; its value, 0 if not is-int
bytes.format-int (n) -> bytes            ; text.group-digits (n ",") -> "-1,234,567"
text.pad-left (s w c) text.pad-right (s w c) -> bytes   ; to w bytes with byte c (32 = space)
text.repeat (s n) -> bytes
text.is-digit (c) -> int                 ; c in 0-9 (an int byte)
; joining
bytes.join (parts) text.join (parts sep) sys.unlines (lines) -> bytes   ; unlines: each line + \n
; JSON
json.quote (s) -> bytes                  ; a JSON string literal with escapes, quotes included
; sorting (stable) and arrays
sort.bytes (a) sort.ints (a) sort.unique-bytes (a)                       ; sorted copies (lib/sort.pure)
sort.order-ints (keys) sort.order-bytes (keys) -> (arr int)                 ; the permutation
sys.where (flags) -> (arr int)               ; indices of nonzero flags; sys.pick (a ix) -> (arr bytes)
sys.flatten (arrays) -> (arr bytes)
; UTF-8 (by code point)
utf8.count (s) -> int; utf8.slice (s from to) -> bytes
```

## 7. Commands

```
build/pure test FILE.pure                     # run the tests
PURE_TEST_ONLY=t-a build/pure test FILE.pure  # only tests named t-a*
build/pure prove FILE.pure                    # prove the claims
build/pure debug FILE.pure --test NAME        # replay one test with every call and binding shown
build/pure map lib/X.pure NAME...           # a library function's source and signature
```

