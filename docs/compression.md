# Compression: DEFLATE, gzip, zlib and ZIP

Status: built. Three native primitives do the byte work (`src/deflate.c`), and `lib/zip.pure` builds the formats on them in Pure. `examples/ziptool.pure` is a command-line archiver over both.

## Primitives

| Primitive | Type | Meaning |
|---|---|---|
| `(deflate s level)` | `bytes int -> bytes` | The raw DEFLATE stream (RFC 1951) of `s`. Level 0 stores; 1 to 9 trade speed for size as zlib's do, and a negative level means 6. |
| `(inflate s off max)` | `bytes int int -> bytes` | Decodes the stream that starts at `s[off]`. The result is 1 status byte (0 ok, 1 corrupt, 2 longer than `max`, 3 truncated), then 8 bytes little-endian giving where the stream ended in `s`, then the data. The data is empty unless the status is 0. |
| `(crc32 crc s)` | `int bytes -> int` | CRC-32 (the zip/gzip/PNG polynomial) of `s`, continued from `crc`. Start from 0. |

Both directions are total:

- **inflate** answers a status for every input. Its only trap is arena exhaustion, and that happens only when the arena is smaller than `max`. Input is decoded straight into the arena. A stream that would grow past `max` stops at `max` and reports status 2, so a "zip bomb" is an outcome the program handles.
- **deflate** is deterministic: the same bytes on every machine. It uses only integers, and every tie (hash chains, Huffman construction) is broken by position or by symbol. A gzip of `src/codegen.c` is byte-identical on x86-64 and on ARM64 under qemu.

The prover sees the three primitives as uninterpreted functions of their arguments. A proof about a program that compresses therefore holds for any compressor. It does not prove that inflate inverts deflate. The tests and the cross-checks below establish that.

## In WebAssembly

`lib/zl.pure` holds the same three primitives written in Pure: `zl.deflate`, `zl.inflate` and `zl.crc32`. Each follows `src/deflate.c` step by step, so the output is the same bytes. For `inflate` it also gives the same status and end offset on every input, including corrupt and truncated ones. `pure wasm` compiles a call to a primitive as a call to its definition there, and loads the file when a module reaches one (`docs/frontend-wasm.md`). The deflate side computes the hash chains up front. Positions are inserted in order, so the C's 32 KiB ring `prev[c & 32767]` equals a full `prev[c]` everywhere the search reads it. The file uses only primitives, and its tests compare it with the C natively.

## lib/zip.pure

Every reader returns `zip.got`: `(ok (data bytes) (end int))`, `(corrupt)`, `(too-big)`, `(truncated)` or `(bad-check)`. `end` is where the input stopped being read, so a caller can find what follows a stream.

| Function | What it does |
|---|---|
| `zip.deflate`, `zip.inflate`, `zip.inflate-at` | Raw DEFLATE. |
| `zip.gzip s level`, `zip.gunzip s max` | One gzip member. The header has no name and time 0, so the same input always gives the same file. Reading skips the optional fields (FEXTRA, FNAME, FCOMMENT, FHCRC) and checks the CRC-32 and the length. |
| `zip.zlib s level`, `zip.unzlib s max` | zlib streams (PNG, PDF, HTTP `deflate`). The Adler-32 is checked, and a preset dictionary is reported as corrupt. |
| `zip.entries s`, `zip.find es name`, `zip.read s e max` | Reading a ZIP archive. Entries come in central directory order. An archive whose directory does not add up gives no entries. `zip.read` handles stored and deflated entries and checks the CRC-32. |
| `zip.archive names files level` | Writes a ZIP archive. Each file is deflated when that saves space and stored otherwise. Names are flagged UTF-8, and every time is 1980-01-01, so the same input gives the same archive. |
| `zip.add name data level at`, `zip.next-at p`, `zip.central es start` | Writes an archive in pieces, so it never has to be one value. `zip.add` gives a `zip.piece`: the bytes of one file (local header and data) whose header sits at offset `at`, and its `zip.entry`. A program writes each piece's `out` as soon as it is made, keeps only the entries, and ends with `zip.central`, the central directory and end records for those entries with the directory at `start`. The pieces and directory concatenated are exactly `zip.archive`'s bytes. |
| `zip.crc32`, `zip.adler32` | The checksums. |

ZIP64 is read and written. The writer adds a ZIP64 extra field to an entry whose size or offset passes 4 GiB, and ZIP64 end records (with their locator) when there are 65,535 or more entries or the directory starts or ends past 4 GiB; otherwise the archive is plain ZIP, as before. The reader takes the count and directory offset from the ZIP64 records when the end record says so, and the 64-bit sizes and offsets from each entry's extra field.

Checked with Python's `zipfile`: a 70,000-entry archive written by Pure reads back whole (`testzip` clean); a central directory written for entries at offsets past 4 GiB with a 5 GB entry, placed at 9.4 GB in a sparse file, gives Python the right sizes, offsets and CRCs; and an archive Python wrote with `force_zip64=True` is a test in `lib/zip.pure`.

Limits: no encryption, and only the stored and deflate methods. A file's data is still one value in memory (pieces stream across files, not within one), and reading takes the archive as one value. gzip reading takes only the first member.

## examples/ziptool.pure

```
pure run lib/bytes.pure lib/text.pure lib/path.pure lib/sys.pure lib/binary.pure lib/zip.pure examples/ziptool.pure zt.main CMD ...
  c OUT FILES... | t ARCHIVE | x ARCHIVE DIR | gz FILE | gunzip FILE.gz
```

Extraction refuses the whole archive if any name is absolute or has a `..` part ("zip slip"), and nothing is written in that case. It also refuses it if any entry fails its check or inflates past 1 GiB.

## Checked

All on the sandbox Xeon.

- **Against Python's zlib (raw, wbits -15):**
  - 157 inputs: random bytes, text, runs, mixed, and slices of the source and the binary, from 0 bytes to 3 MB.
  - Our deflate at levels 0, 1, 4, 6 and 9 decodes in zlib to the same bytes.
  - zlib's output at levels 1, 6 and 9 decodes in our inflate to the same bytes, with the right end offset.
  - No mismatches.
- **Damaged input under ASan and UBSan:**
  - 400 streams with flipped bits, cut short or replaced by noise: no memory errors. The statuses were 159 corrupt, 86 truncated and 155 decoded (a flip inside a literal still decodes).
  - Three 3 MB random inputs: corrupt, no errors.
- **Interop with other tools:**
  - Python's `zipfile` reads archives written by `ziptool c`: deflated and stored entries, CRCs, the UTF-8 flag. `unzip -l` lists them.
  - `ziptool x` extracts an archive that Python wrote, with a directory entry, a 100 KB random file and a stored file, byte for byte.
  - `gzip -t` accepts our `.gz`, and `ziptool gunzip` reads `gzip -9` output.
- **Size against zlib (bytes, raw DEFLATE):**

| Input | Level | Pure | zlib |
|---|---|---|---|
| `src/codegen.c`, 71,687 B | 1 | 24,675 | 26,352 |
| | 6 | 22,015 | 22,039 |
| | 9 | 21,959 | 21,964 |
| `build/pure`, first 3 MB | 1 | 1,227,194 | 1,251,260 |
| | 6 | 1,141,012 | 1,143,140 |
| | 9 | 1,138,104 | 1,138,261 |

- **Speed on 67.5 MB of base64 text:**
  - deflate at level 6: 2.15 s, against 2.90 s for `gzip -6`.
  - inflate: 0.36 s (about 185 MB/s of output).
  - `ziptool gz` on the 4.2 MB `pure` binary: 0.20 s. `ziptool gunzip` of the result: 0.03 s.
