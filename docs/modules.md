# Modules

A file can declare a module as its first form:

```
(module cart)
(rec .item (name bytes) (qty int) (price int))
(def .total ((xs (arr .item))) ...)        ; cart.total
(test .total-prices (== (.total (.lines)) 390))
```

In that file a name written `.x` means `cart.x`. This works wherever a name goes: a definition, a call, a type in a parameter, field or `(arr T)`, the type argument of `new`, `.`, `make`, `case` and `zero`, a test or claim name, a generic template, and a generic argument after `<` or `,` (`.first<int>` is `cart.first<int>`, `list.option<.item>` is `list.option<cart.item>`). Other modules' names are written in full (`stock.item`, `bytes.concat`). Every top-level definition in a module file must be in the module. `(def b ...)` there is an error that suggests `.b`, so a file can never define a name outside its own namespace. That is what stops two app files from silently colliding on `chars`, `mine` or `abs` (`docs/crux-gaps.md`).

Sum variants and record fields are not names in the store: they live inside their type, so they take no prefix (`(make .state paid 300)`, `(. .item qty it)`).

## Why it is spelling only

A module is a rewrite of the text as it is read, before anything parses it:

- `.x` at the start of a name becomes `P.x`.
- The `(module P)` form becomes spaces, so lines and diagnostics stay where they were.
- Strings and comments are left alone.

So the store holds exactly what it would hold if the file were written out with `P.` in full. Hashes, code keys, traces, test selection and proofs cannot tell the two apart. Names stay global, and calls still resolve by name. No name's meaning depends on which files are loaded or in what order, and there is still no `use` form (`docs/design.md`, "Several files load into one store"). Hot reload and `pure watch` rewrite each saved text the same way before diffing it, and bundles (`pure build` of a program) carry the rewritten text.

A dot followed by a digit (`.5`) or by another dot is not a name, and neither is the field operator `(. R f x)`, whose dot stands alone.

## Example

`examples/modules/stock.pure` and `examples/modules/cart.pure` both define `item`, `none` and `total`. The cart checks stock through `stock.count-of`, and a test calls both `total`s side by side:

```
pure test lib/bytes.pure examples/modules/stock.pure examples/modules/cart.pure
```

## Limits

- No aliases (`(import stock as s)`). A module is reached by its full name.
- Renaming a module in a live session (`pure watch`, `pure serve --reload`) works like renaming every definition in the file. A module with generic templates is the exception: there the rename is refused, so restart.
- The libraries in `lib/` predate modules and keep their hand-written prefixes. They mean the same thing.
