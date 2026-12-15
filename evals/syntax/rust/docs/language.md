# Pure for agents: the one-page reference

Read this before writing Pure. Pure source files end in `.pr`; their syntax is close to Rust, but Pure is a small, total,
expression-only language: no statements, no mutation, no recursion, no methods, no traits, no references or lifetimes.
Every `build/pure` command takes `.pr` files directly (`build/pure test kit.pr`).

## 0. How to work: fewest tool calls

Every tool call is a round trip, and most of the cost of a build is calls spent looking things up one at a time and checking output by hand.

1. **Learn in one call.** Read this page whole with your file-reading tool.
2. **Do not read libraries.** The library card (section 6) is the API you need. Look up only a name the card lacks: `build/pure map lib/X.pure NAME...` (library sources are written in Pure's core notation, see section 8).
3. **Write a whole function (or program) in one write.** Do not grow it piece by piece.
4. **Check with tests.** Put `test` items in the file for every worked example and error rule of the spec, and run `build/pure test FILE.pr`; a failing test prints the false subexpression and its operands.
5. **Read the error before you look anything up.** Errors give `file:line` and the likely repair.

## 1. Items

```
// load: lib/bytes.pure lib/text.pure          (first line: the library files this file needs)
fn add(a: int, b: int) -> int { a + b }        // every parameter has a type; -> int may be left out
fn greet(name: bytes, n: int) -> bytes { cat("hi ", name, "#", bytes.format_int(n)) }
fn seven() -> int { 7 }                        // a constant is a 0-parameter fn: seven()
struct pt { x: int, y: int, tag: bytes }       // immutable record
enum shape { circle(r: int), rect(w: int, h: int), dot }
fn first<T>(a: [T], d: T) -> T { get(a, 0, d) }      // generic; call as first::<bytes>(xs, "")
test add_works { add(2, 3) == 5 }              // passes iff the expression is nonzero (true)
prove add_comm(a: int, b: int) { add(a, b) == add(b, a) }   // a claim: true for ALL inputs, proved by the solver
```

- Types: `int` (64-bit), `bytes` (a byte string; all text is bytes), `float`, `db` (persistent ordered map), `[T]` (array),
  a struct or enum name, a generic instance `list.option<int>`. There is no `bool`: conditions are ints, `true` is 1 and
  `false` is 0, and any nonzero int is true. A function takes at most 6 parameters.
- Names: `a-z`, digits and `_`. Library functions have a module prefix: `bytes.find`, `json.quote`, `text.split`.
- All files load into one global namespace: defining a name twice is an error (tests too: prefix them, `t_...`).
- Comments: `//` to the end of the line.

## 2. Expressions

Everything is an expression; a function body is a block whose value is its last expression.

| Form | Meaning |
|---|---|
| `{ let x = v; let y = w; expr }` | bindings, then the block's value (no `;` after the last expression; no `mut`) |
| `if c { a } else if c2 { b } else { e }` | `else` is required (every expression has a value) |
| `a + b - c * d / e % f`, `-x` | int arithmetic, wrapping at 64 bits |
| `== != < <= > >=` | int comparisons, giving 1 or 0; they do not chain |
| `&& \|\| !` | logical, short-circuit, giving 1 or 0 |
| `& \| ^ << >>` | bitwise and shifts |
| `f(x, y)`, `bytes.find(s, p)` | a call |
| `p.x` | read field `x` of struct value `p` |
| `pt { x: 1, y: 2, tag: "a" }` | build a struct (every field) |
| `pt { x: 5, ..p }` | a copy of `p` with some fields replaced |
| `shape::circle(5)`, `shape::dot` | build an enum variant |
| `match s { shape::circle(r) => .., shape::rect(w, h) => .., shape::dot => 0 }` | exactly one arm per variant, fields bound by position (`_` skips one) |
| `T::default()` | 0, `""`, an empty array, a struct of zeros, or the first variant |
| `for i in lo..hi fold acc = init { body }` | a loop is a fold: `acc` starts as `init`, each step's value is the next `acc`, the result is the last `acc` |
| `for i in lo..hi fold acc = init while cond { body }` | the same, stopping once `cond` is 0 (tested before each step) |
| `arr(n, \|i\| body)` | an array of `n` elements, element `i` is `body` |
| `[a, b, c]` | an array literal (not empty: `arr(0, \|i\| "")` is an empty `[bytes]`) |
| `bytes(n, \|i\| body)` | a byte string of `n` bytes, byte `i` is the low byte of `body` |
| `flat(n, \|i\| piece)` | `n` byte-string pieces concatenated in one pass |
| `cat(a, b, c, ...)` | byte strings concatenated |
| `"..."` | a bytes literal; escapes `\\ \" \n \t \r \0 \xHH` |

Built-in functions: `len(a)` (array or bytes length), `get(a, i, default)` (element `i`, or `default` when out of range),
`bget(s, i, default)` (byte `i` of a byte string as an int), `set(a, i, v)` and `bset(s, i, v)` (a copy with one element
replaced), `min(a, b)`, `max(a, b)`, `bytes_same(a, b)`. There is no indexing syntax (`a[i]`) and no method syntax (`a.len()`).

## 3. Semantics that bite

- **No recursion,** direct or mutual, and no unbounded loops, so every program terminates. Loops are `for ... fold` with explicit bounds.
- **Everything is immutable.** "Update" means building a new value: `pt { x: 5, ..p }`, `set(a, i, v)`.
- **Arithmetic is total.** `x / 0` is 0, `x % 0` is x, `+` and `*` wrap at 64 bits, shift amounts are taken mod 64.
- **Reads are total.** `get` and `bget` return their default when the index is out of range.
- **Byte strings are compared with `bytes.eq(a, b)`.** `==` is for ints; `s == "GET"` (a string literal on one side) is
  allowed and means `bytes.eq(s, "GET")`. `bytes.compare(a, b)` gives -1/0/1.
- **No `bool`, no `char`, no `Option`.** A byte is an int (`bget(s, 0, 0) == 45` for `-`), a flag is 0/1, and "not found" is a value such as -1.
- **Fields starting with `_` are sealed:** only the struct's own module may build it or read them.
- **Loops update in place only when every step ends in a struct literal or `set`.** For a loop over several variables, make
  them one struct and end every branch of the body with `S { a: .., b: .., out: set(s.out, i, v) }` (with every field);
  `S { a: 1, ..s }` on the loop's own accumulator copies its arrays every step.

## 4. Tests and claims

- `test NAME { expr }` must be closed: no inputs, no I/O. A failing test prints the false subexpression and its operands' values.
- `prove NAME(params) { expr }` must hold for every input. State an implication as `!pre || post`. A claim named
  `wrong_*` is meant to be false. The prover tries random samples first, so a false claim is refuted fast, with a counterexample.
- `build/pure test FILE.pr` runs the tests; `PURE_TEST_ONLY=t_a,t_b build/pure test FILE.pr` runs those name prefixes;
  `build/pure prove FILE.pr` the claims.

## 5. Loops in place of recursion

Design the algorithm as you would with mutable variables, then translate it mechanically.

| You would write | Write |
|---|---|
| `let mut s = 0; for i in 0..n { s += f(i); }` | `for i in 0..n fold s = 0 { s + f(i) }` |
| a loop with variables `cur`, `err`, `out[]` | `for i in 0..n fold s = R { cur: .., err: .., out: .. } { BODY }`: the variables are one struct `R`; every branch of BODY ends in `R { ... }` with each field's next value |
| `out[i] = v` inside that loop | `out: set(s.out, i, v)` as that field's next value: updated in place |
| `break` / return early | `for i in 0..n fold s = START while !s.done { BODY }`, or keep a `done` field and return `s` unchanged once it is set |
| a recursive walk or parser | an explicit stack: an `[int]` field plus a depth field in the state; bound the loop by the input length |
| building a list of unknown length | compute its length first, then `arr(n, \|i\| ...)`; or build an array of arrays and `sys.flatten` it. Appending in a loop copies the array each step |
| filter | `sys.pick(a, sys.where(arr(len(a), \|i\| KEEP)))` |

```
fn digits_sum(s: bytes) -> int {
  for i in 0..len(s) fold acc = 0 {
    let c = bget(s, i, 0);
    if c >= 48 && c <= 57 { acc + (c - 48) } else { acc }
  }
}
fn first_space(s: bytes) -> int {                      // -1 if none
  for i in 0..len(s) fold k = -1 while k < 0 { if bget(s, i, 0) == 32 { i } else { k } }
}
struct split_st { start: int, n: int, out: [bytes] }   // split at commas, in one loop with state
fn csv_simple(s: bytes) -> [bytes] {
  let n = bytes.count_byte(s, 44) + 1;
  let st = for i in 0..len(s) + 1 fold st = split_st { start: 0, n: 0, out: arr(n, |j| "") } {
    if i == len(s) || bget(s, i, 0) == 44 {
      split_st { start: i + 1, n: st.n + 1, out: set(st.out, st.n, bytes.slice(s, st.start, i)) }
    } else { st }
  };
  st.out
}
```

## 6. The library card

Every call below, with its parameters, result and edge cases. Module `X.` is in `lib/X.pure`; list the files you use on
the first line (`// load: lib/bytes.pure lib/text.pure lib/sys.pure lib/json.pure`).

```
// lines, fields, words
sys.lines(s) -> [bytes]                 // without \n or \r\n
sys.split(s, c) -> [bytes]              // by byte c, empty fields kept: "a::b" -> [a, "", b]; "" -> [""]
text.split(s, sep) -> [bytes]           // by a byte string
text.split_once(s, sep, side) -> bytes  // side 0: before the first sep, 1: after it ("" if none)
sys.words(s) -> [bytes]                 // runs of non-space bytes
// trim, find, compare
bytes.trim(s) text.trim_left(s) text.trim_right(s) -> bytes   // ASCII whitespace
bytes.find(s, p) -> int                 // first index of p, or -1; text.find_from(s, p, from)
bytes.index_of_byte(s, c) -> int        // -1 if absent; bytes.count_byte(s, c)
bytes.starts_with(s, p) bytes.ends_with(s, p) bytes.contains(s, p) -> int
bytes.eq(a, b) -> int                   // bytes.compare(a, b) -> -1/0/1 bytewise
bytes.slice(s, from, to) -> bytes       // [from, to), clamped
text.replace(s, old, new) bytes.to_lower(s) bytes.to_upper(s) -> bytes
// numbers and layout
bytes.is_int(s) -> int                  // [+-]?[0-9]+ ; text.all_digits(s): [0-9]+ only
bytes.parse_int(s) -> int               // its value, 0 if not is_int
bytes.format_int(n) -> bytes            // text.group_digits(n, ",") -> "-1,234,567"
text.pad_left(s, w, c) text.pad_right(s, w, c) -> bytes   // to w bytes with byte c (32 = space)
text.repeat(s, n) -> bytes
text.is_digit(c) -> int                 // c in 0-9 (an int byte)
// joining
bytes.join(parts) text.join(parts, sep) sys.unlines(lines) -> bytes   // unlines: each line + \n
// JSON
json.quote(s) -> bytes                  // a JSON string literal with escapes, quotes included
// sorting (stable) and arrays
sort.bytes(a) sort.ints(a) sort.unique_bytes(a)                       // sorted copies (lib/sort.pure)
sort.order_ints(keys) sort.order_bytes(keys) -> [int]                 // the permutation
sys.where(flags) -> [int]               // indices of nonzero flags; sys.pick(a, ix) -> [bytes]
sys.flatten(arrays) -> [bytes]
// UTF-8 (by code point)
utf8.count(s) -> int; utf8.slice(s, from, to) -> bytes
```

## 7. Commands

```
build/pure test FILE.pr                     # run the tests
PURE_TEST_ONLY=t_a build/pure test FILE.pr  # only tests named t_a*
build/pure prove FILE.pr                    # prove the claims
build/pure debug FILE.pr --test NAME        # replay one test with every call and binding shown
build/pure map lib/X.pure NAME...           # a library function's source and signature
```

## 8. Library sources and messages

Library sources (`lib/*.pure`) and some compiler messages use Pure's core notation, an S-expression form of the same
language: `(def bytes.find ((s bytes) (p bytes)) int BODY)` is `fn bytes.find(s: bytes, p: bytes) -> int { BODY }`,
`(f a b)` is `f(a, b)`, `(. x p)` is `p.x`, `(new pt 1 2 "a")` is `pt { x: 1, y: 2, tag: "a" }`, `(if c a b)` is
`if c { a } else { b }`, and a `-` inside a core name is `_` here (`bytes.format-int` is `bytes.format_int`).
