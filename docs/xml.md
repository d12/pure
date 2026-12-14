# Reading XML and HTML

`lib/xml.pure` is a tolerant tokenizer for both XML and HTML. It is not a validator. It reads well-formed XML exactly, and reads real-world HTML the way a person would. It is built for the reading Crux does (`docs/crux-gaps.md`, gap 8):

- `.xlsx` sheets: shared strings and cells (`examples/xlsx.pure`).
- The `<title>` and Open Graph tags of pages that coaches link.
- Images on gym websites.

```
pure test lib/bytes.pure lib/utf8.pure lib/xml.pure my.pure
```

## The document

`(xml.parse s)` gives an `xml.doc`: the source plus arrays of token offsets. Nothing is copied at parse time. Names, attributes and text are sliced and decoded when asked for.

The token kinds are:

| Kind | Meaning |
|---|---|
| 1 | An open tag. |
| 2 | A close tag. |
| 3 | An empty element: `<x/>`, or an HTML void element. |
| 4 | Text. |
| 5 | CDATA. |
| 6 | A comment, processing instruction or doctype. |

An element at token `i` holds tokens `i+1` to `(xml.close d i) - 1`. `(xml.parent d i)` is its enclosing element, or -1 at the top level.

HTML tolerance:

- Void elements (`br`, `img`, `meta`, `link`, `input`, ...) need no close tag.
- `<script>` and `<style>` hold raw text, so `if (a<b)` or a `'</p>'` inside a script does not end anything.
- A close tag closes every element left open inside it, so `<p>One<p>Two</body>` gives two paragraphs.
- A close tag that matches nothing is ignored.
- A document that ends early ends its open elements.
- A `<` that starts no tag (`a < b`) is text.

Names match ASCII case-insensitively, on the local part after any prefix. So `"title"` finds `<Title>`, `<TITLE>` and `<dc:title>`. `xml.name` returns the name as it was written.

## Functions

| Function | Result |
|---|---|
| `xml.parse s` | The document. |
| `xml.count d`, `xml.kind d i`, `xml.is-elem d i` | Tokens. |
| `xml.name d i`, `xml.is d i name` | The tag name, and a match on the local name. |
| `xml.close d i`, `xml.parent d i`, `xml.children d i` | Structure. Pass `i = -1` for the top level. |
| `xml.first d i name`, `xml.all d i name`, `xml.find d from to name` | Descendants by name, in document order. |
| `xml.attr d i name`, `xml.has-attr d i name` | Attribute values, decoded. They may be quoted with `"` or `'`, unquoted, or a bare boolean, in any case. Quoted values are skipped while scanning, so `title="x href=y"` does not hide a later `href`. |
| `xml.text d i` | All text inside an element, decoded and joined. CDATA is taken as written. |
| `xml.raw-text d i`, `xml.unescape s` | One token's text, and entity decoding. Decoding covers the five XML entities, `&#N;` and `&#xH;` as UTF-8, and the HTML names pages use most (`nbsp`, `mdash`, `hellip`, quotes, `copy`, `reg`, `trade`, `euro`). An unknown or unterminated entity stays as written. |
| `xml.title d`, `xml.meta d key` | The trimmed `<title>`, and the `content` of `<meta property=key>` or `<meta name=key>`, for link previews. |

Every function is total. A missing element is -1, and a missing attribute or text is `""`.

## Measurements

All on the sandbox Xeon.

- **A 6.1 MB generated sheet** (100,000 `<row>` elements with two cells each): building the text, parsing and collecting all 200,000 `<c>` elements takes 0.24 s. Python's `xml.etree.ElementTree` (expat in C) parses the same text in 0.21 s, and `html.parser` takes 1.90 s.
- **Reading every row's `r` attribute** on the same input: 0.22 s.
- **`examples/xlsx.pure`** on a 2.3 MB `.xlsx` written by openpyxl (100,000 rows by 4 columns) prints the CSV in 1.37 s. `openpyxl.load_workbook(read_only=True)` takes 2.72 s just to iterate the rows.
- **Agreement with openpyxl:** a book with a UTF-8 name, a cell holding `<`, `&` and quotes, an empty cell, a skipped row and 2,000 numeric rows gives the same values as openpyxl in every one of its 2,005 rows.

Both passes, tokenizing and matching tags, keep their state in a single owned int array (`docs/design.md`, in-place updates), so parsing is linear. A first draft let an inner loop's result pass through a `let` and copied the array at every close tag: 1,000 rows took 9.6 s. Handing the block on in spine position fixed it.

## Limits

- No DTDs and no namespace URIs. A prefix is part of the name, and matching ignores it.
- No streaming: the document is one value.
- Text is joined from every descendant, so `<p>a<b>b</b></p>` reads `ab`.
- `.xlsx`: `examples/xlsx.pure` reads the first sheet (`sheet1.xml`) and shows cells as stored. It does not apply number formats, so a date shows as its serial number.
