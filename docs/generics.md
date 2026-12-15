# Generics

Pure's generics are templates instantiated by name. A template is a `def`, `rec` or `sum` with type parameters:

```
(generic (T) (def list.reverse ((a (arr T))) (arr T) (arr (len a) i (get a (- (- (len a) 1) i) (zero T)))))
(generic (A B) (rec pair (a A) (b B)))
(generic (T E) (sum result (ok (v T)) (err (e E))))
```

An instance is a symbol, `NAME<A,...>`, written wherever a name can go: a call `(list.reverse<bytes> xs)`, a type `(arr pair<bytes,int>)`, `(new pair<bytes,int> "x" 1)`, `(. pair<bytes,int> a p)`, `(make result<int,bytes> err "no")`, `(case result<int,bytes> r ...)`, and inside other templates (`(list.take<T> ...)`). A type argument is `int`, `bytes`, `db`, `[X]` for `(arr X)`, or a record or sum name, which may itself be an instance: `list.first<box<int>>`, `list.flatten<[int]>`. There is no inference: the instance names its types. That keeps the type check local (a call's type is its callee's signature, as before) and makes every instance's name its exact meaning.

`(zero T)` is the zero value of a type: `0`, `""`, an empty array, a record of zeros, a sum's first variant (a type it names must be defined before the form that uses it). Generic code needs it for `get` defaults; it is also handy anywhere a default is needed.

## How it works

Loading a form first collects the instance names it mentions that do not exist yet. Each is instantiated: the template's text with each parameter replaced (`T` by `(arr int)` in type position, by `[int]` inside another instance's `<...>`) and its name replaced by the instance name, loaded as ordinary definitions before the form, as a table's expansion is (`src/generic.c`). `PURE_SHOW_GENERICS=1` prints each instance's text.

So an instance is a monomorphic definition like any other:

- **Codegen** sees nothing new; an instance of `list.reverse` over `bytes` and one over `int` compile to the same machine code, since codegen never sees types, but each is its own definition with its own slot.
- **Proofs** work on instances unchanged: `list-reverse-twice` and `list-insert-at` in `lib/list.pure` are proved about `list.reverse<int>` and `list.insert<int>`.
- **Hashing, traces and selection** are per instance. An instance's name fixes its text, so two files naming `list.reverse<bytes>` get one definition, and its Merkle hash, code key and proof key are the same wherever it is used.
- **A call to the template itself** (`(list.reverse xs)`) is refused with the template's type parameters and the instance to write (`call to list.reverse, a generic template (T): call an instance ... (list.reverse<T> ...)`), not as an undefined function.
- **Errors** in an instance report the line of the form that named it: `g4.pure:2: f<bytes>: argument 1 of + (primitives take ints): expected int, got bytes`.

Templates are not definitions: they are not type-checked until instantiated (like C++ templates, unlike Rust), and only the instances any loaded form names exist.

## The library

`lib/list.pure`: `reverse slice take drop concat push set insert remove repeat first last pick where flatten chunks at` for arrays of any type, `option<T>` (`none`, `some`; `option.get`, `option.is-some`) and `result<T,E>` (`ok`, `err`; `result.get`). Sorting stays by key (`lib/sort.pure`): there are no closures, so a generic sort cannot take a comparison, but `(list.pick<T> xs (sort.order-ints keys))` sorts any array by any key. `examples/generics.pure` has a generic pair, `zip` and a generic top-k by score over records.

## In the edit loop and under reload

`pure session` takes a new `(generic ...)` as an edit (registered, nothing compiled) and instantiates, compiles and links the instances an edit names before the edit itself. A changed template is one atomic group edit (`gen_reinstance`, `src/generic.c`): every instance that exists is re-made from the new text and the group goes through `put_group` like a table edit, so selection reruns the tests whose traces hold a changed instance; if any instance fails to check, the old template comes back and the store is unchanged. `pure serve --reload` and `pure watch` do the same on a save: a new or changed template replaces the old one, its instances join the save's changed definitions, and a refused save puts the old template back. A changed template that now names an instance that does not exist yet is refused (the instance is made when a form names it).

## Limits

- No inference, no constraints (bounds such as "T is comparable") and no higher-order functions, so generic code can move values of `T` around but not inspect them. Comparison is by key, as above.
- A template is checked only when instantiated, so an error in one shows up at its first use.
- Changing a template's number of type parameters while instances exist is refused (their names no longer fit).
