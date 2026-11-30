# Scalar Data Types

Every value in Rayforce has a type. Scalars are the atomic building blocks — integers, floats, dates, strings, and more. Vectors are typed arrays of these scalars.

## Type Reference

All scalar types, their internal constants, storage sizes, and Rayfall literal syntax:

| Name | Constant | Value | Size | Null Literal | Rayfall Literal |
|---|---|---|---|---|---|
| **Boolean** | `RAY_BOOL` | 1 | 1 byte | none | `true` / `false` |
| **Unsigned byte** | `RAY_U8` | 2 | 1 byte | none | `0x42` |
| **Short integer** | `RAY_I16` | 3 | 2 bytes | `0Nh` | Small integers |
| **Integer** | `RAY_I32` | 4 | 4 bytes | `0Ni` | `42i` |
| **Long integer** | `RAY_I64` | 5 | 8 bytes | `0Nl` | `42` |
| **Single float** | `RAY_F32` | 6 | 4 bytes | `0Ne` | `1.5e` |
| **Double float** | `RAY_F64` | 7 | 8 bytes | `0Nf` | `3.14` |
| **Date** | `RAY_DATE` | 8 | 4 bytes | `0Nd` | `2024.01.15` |
| **Time** | `RAY_TIME` | 9 | 4 bytes | `0Nt` | `09:30:00.000` |
| **Timestamp** | `RAY_TIMESTAMP` | 10 | 8 bytes | `0Np` | `2024.01.15D09:30:00.000000000` |
| **GUID** | `RAY_GUID` | 11 | 16 bytes | `0Ng` (the all-zero GUID) | `(as 'GUID "...")` |
| **Symbol** | `RAY_SYM` | 12 | Adaptive (8/16/32/64-bit) | `'` (empty symbol) | `'AAPL`, `[AAPL GOOG]` |
| **String** | `RAY_STR` | 13 | 16 bytes per element | `""` (empty string) | `"hello"` |
| **Timespan** | `RAY_TIMESPAN` | 16 | 8 bytes | `0Nn` | `1D`, `0D01:00:00.000000000` |

TIMESPAN is a signed nanosecond duration. See [duration syntax, arithmetic, and migration](../guides/timespan.md). Internal tags 14 and 15 remain reserved.

!!! note "Null handling"
    Nulls are sentinel-encoded directly in the data array (`INT64_MIN` for `i64`, `NaN` for `f64`, the type-correct reserved value otherwise), not a separate bitmap; the `HAS_NULLS` attribute is a fast "may contain nulls" hint. Parseable null literals are `0Nh` (i16), `0Ni` (i32), `0Nl` (i64), `0Nf` (f64), `0Ne` (f32), `0Ng` (guid), `0Nd` (date), `0Nt` (time), `0Np` (timestamp), and `0Nn` (timespan). `RAY_BOOL` and `RAY_U8` have no null value. `RAY_SYM`'s null is the empty symbol `'` and `RAY_STR`'s is the empty string `""`: `(nil? ')` and `(nil? "")` are `true`. Use `nil?` to test for null.

!!! note "Note"
    RAY_SYM and RAY_STR are both string types but serve different purposes. Symbols are dictionary-encoded (interned integers) — ideal for categorical data with repeated values like stock tickers or country codes. Strings are variable-length and stored inline or in a pool — ideal for free-form text.

## Atoms vs Vectors

Every `ray_t` object has a `type` field (a signed 8-bit integer). The sign distinguishes atoms from vectors:

- **Negative type** — atom (scalar). A single value stored directly in the 64-byte header. For example, `-RAY_I64` (-5) is a 64-bit integer atom.
- **Positive type** — vector. A typed array of elements stored in the `data[]` flexible array member following the header.
- **Zero** — `RAY_LIST`. A boxed heterogeneous container of `ray_t*` pointers.

```lisp
; Atom: single value, negative type internally
ray> 42
42

; Vector: typed array, positive type internally
ray> [1 2 3]
[1 2 3]

; Check with meta
ray> (meta 42)
{type:i64}
ray> (meta [1 2 3])
{type:I64 len:3}
```

## The ray_t Header

Every Rayforce object begins with a 64-byte `ray_t` header (one cache line). This is the fundamental building block — atoms, vectors, lists, tables, and functions all start with this structure.

### Byte Layout

```c
/*
 * ray_t — 64-byte block header (union)
 *
 * Bytes  0-15:  b16 — per-type inline bytes
 *   Vectors:    statistics slot (stat_lo / stat_hi); Bits: stat_lo
 *               is the number of true rows; Range / Const: min / max;
 *               Packed: bounds of the non-null rows
 *   Atoms:      typed-null bit (b16[0] & 1)
 *   Free:       fl_prev + fl_next (allocator free-list links)
 *
 * Bytes 16-31:  op_a / op_b — operands
 *   Slices:     slice_parent + slice_offset
 *   Stored:     the compressed column's handle (op_a)
 *   Range:      start + step; Const: the value's element bytes
 *   Packed:     base (op_b)
 *   Sidecars:   sc_index + sc_decoded
 *
 * Bytes 32-39:  ctx — by type
 *   SYM vecs:   sym_domain
 *   STR vecs:   str_pool
 *   Linked:     link_target
 *
 * Bytes 40-47:  side — the sidecar (RAY_SIDECAR) or NULL; holds the
 *               attached index (ray_vec_index) and a decoding
 *               vector's pinned decode (Stored, Bits, Range, Const,
 *               Packed)
 *
 * Bytes 48-51:  Metadata
 *   [48] type   — negative=atom, positive=vector, 0=LIST
 *   [49] attrs  — attribute flags (HAS_NULLS, SORTED, ARENA, etc.)
 *   [50] enc    — physical encoding (0 = plain; SYM width codes; view;
 *                stored; bits; range; const; packed8/16/32)
 *   [51] order:6 | mmod:2 — buddy block order (size = 2^order),
 *                memory mode (0=heap, 1=file-mmap, 2=borrowed,
 *                3=shared file-mmap)
 *
 * Bytes 52-55:  rc — reference count (0=free)
 *
 * Bytes 56-63:  Value / length
 *   Atoms:      b8, u8, i16, i32, i64, f64, obj, sdata[7]
 *   Vectors:    len (element count)
 *
 * Byte  64+:    data[] — element storage (flexible array member)
 */
```

### Attribute Flags

The `attrs` byte carries bit flags that modify behavior:

| Flag | Bit | Meaning |
|---|---|---|
| `RAY_ATTR_GRAPH` | `0x02` | `-RAY_I64` atom holds a CSR graph handle |
| `RAY_ATTR_HNSW` | `0x04` | `-RAY_I64` atom holds an HNSW handle |
| `RAY_ATTR_SORTED` | `0x20` | Vector is known to be in non-descending order |
| `RAY_ATTR_HAS_NULLS` | `0x40` | Vector may contain null sentinels (hint) |
| `RAY_ATTR_ARENA` | `0x80` | Arena-allocated; retain/release are no-ops |

An attached accelerator index is not an attribute: it lives in the vector's sidecar (`side`, see [Memory: Sidecar](../architecture/memory.md#sidecar)), and `ray_vec_index(v)` returns it or NULL. Bit `0x08` is free on vectors.

### Physical Encodings

The `enc` byte (header offset 50) says how a vector's elements are stored. Encodings are invisible to the language: the type, display, equality and serialization of an encoded vector are those of the plain vector, and `ray_data()` resolves any encoding.

| Encoding | Value | Meaning |
|---|---|---|
| `RAY_VENC_PLAIN` | `0x00` | Elements are in the payload (a 64-bit `RAY_SYM` vector is plain) |
| `RAY_VENC_CODES8` | `0x01` | `RAY_SYM`: 1-byte codes over the vector's domain, in the payload |
| `RAY_VENC_CODES16` | `0x02` | `RAY_SYM`: 2-byte codes |
| `RAY_VENC_CODES32` | `0x03` | `RAY_SYM`: 4-byte codes |
| `RAY_VENC_VIEW` | `0x40`-`0x43` | A zero-copy window of `slice_parent`, starting at `slice_offset` (test with `ray_is_view(v)`). The low two bits repeat the parent's Codes width: a view of a `RAY_VENC_CODES16` vector is `0x42` |
| `RAY_VENC_STORED` | `0x44`-`0x47` | A compressed (generation-2) column file read in place (test with `ray_is_stored(v)`). `op_a` is the column's refcounted handle; the payload is empty. The low two bits are a `RAY_SYM` column's Codes width, as for a view |
| `RAY_VENC_BITS` | `0x48` | A `RAY_BOOL` vector stored one bit per row, with per-segment summaries (test with `ray_is_bits(v)`; layout below). The payload is owned |
| `RAY_VENC_RANGE` | `0x4C` | An integer sequence: row `i` is `start + i * step` (test with `ray_is_range(v)`; `op_a` / `op_b` hold start and a nonzero step). No payload |
| `RAY_VENC_CONST` | `0x50` | `len` copies of one value (test with `ray_is_const(v)`; `op_a`, and `op_b` for a `RAY_GUID`, hold the value's element bytes). No payload |
| `RAY_VENC_PACKED8` / `16` / `32` | `0x54`-`0x56` | An integer vector as 1, 2 or 4-byte unsigned lanes over a base: row `i` is `base + lane[i]`, the all-ones lane null (test with `ray_is_packed(v)`; `op_b` holds the base; layout below). The payload (the lanes) is owned |
| `RAY_VENC_DICT8` / `16` / `32` | `0x58`-`0x5A` | A vector of few distinct values as 1, 2 or 4-byte codes into a dictionary: row `i` is `dict[code[i]]`, the all-ones code null (test with `ray_is_vdict(v)`; `op_a` holds the dictionary, a plain vector shared by reference; layout below). The payload (the codes) is owned |
| `RAY_VENC_GATHER` | `0x64` | The rows of a source vector at a vector of positions: row `i` is `source[pos[i]]` (test with `ray_is_gather(v)`; `op_a` holds the source, `op_b` the positions, one reference held on each; below). No payload |
| `RAY_VENC_DELTA` | `0x60` | An integer vector whose neighbouring rows lie close (a sorted time column) as a frame of reference per 128-row block: row `i` is its block's base plus a 0 to 8-byte lane, the all-ones lane null (test with `ray_is_delta(v)`; `op_a` holds the order flags, `op_b` the lane bytes; layout below). A block may carry a common step: row `i` is then base plus lane × step. The payload (block directory and lanes) is owned; a window over another Delta's blocks has none |
| `RAY_VENC_DICTB1` / `2` / `4` | `0x5C`-`0x5E` | A Dict whose codes are 1, 2 or 4 bits, packed in 64-bit words, for a dictionary of at most 2, 4 or 16 values; the null is the code equal to the dictionary's size (test with `ray_is_vdictb(v)`; `ray_is_dict_any(v)` takes both code kinds; `.sys.enc` reports `'dict`). The payload (the code words) is owned |
| `RAY_VENC_RUNS` | `0x68` | A vector of runs of equal rows: the runs' end rows then one value per run, row `i` found by a binary search over the ends (test with `ray_is_runs(v)`; `op_a` holds the number of runs and the order flag; layout below). The payload is owned |

Encodings below `RAY_VENC_NONRESIDENT` (`0x40`) keep the elements in the payload, so `ray_data()` returns the payload directly; at and above it the payload does not hold them and `ray_data()` resolves them out of line.

A Stored vector has its logical type (`RAY_I64`, `RAY_SYM`, `RAY_STR`, ...) and its row count in `len`, with the attributes its decode carries. A compressed parted column is Stored too: its type is the parted wrapper's (`RAY_PARTED_BASE` plus the element type) and its `len` the segment count, as for any parted wrapper; its segments are Stored or plain vectors. The scans, aggregates, gathers and range and point reads that know the encoding read the file by range, a vector at a time, and decode a whole column only into a cache that the end of a statement may drop. Any other reader calls `ray_data()`, which decodes the whole column once (the same decode the cache holds, so it is never decoded twice), publishes it in the vector's sidecar and keeps it for the vector's lifetime: the pointer stays valid while the vector lives, and header copies share it. A zero-length Stored vector decodes nothing. `ray_data()` has no error channel: when that decode fails (out of memory, an interrupt, an unsupported floating-point environment) it returns NULL and leaves the message in `ray_error_msg()`. A `RAY_STR` vector's string pool is published with the decode, so read the elements (`ray_data()`, `ray_str_vec_get`) before the pool. A write never happens in place: `ray_cow` turns a Stored vector into a plain copy of its contents (a `RAY_SYM` one keeps its Codes width) and leaves the original, its cache and its pinned decode as they were.

A `RAY_SYM` vector's index width is its Codes encoding, read with `ray_sym_w(v)` (one of `RAY_SYM_W8/W16/W32/W64`; a view carries its parent's width in its own `enc`, so the read is the same for both) and set on a fresh vector with `ray_sym_set_w(v, w)`. It is not an attribute bit.

A column file records the encoding in the same header byte: a SYM column's width is its `enc`, and a Bits, Range, Const, Packed, Delta or Runs column file holds that encoding's header fields and payload exactly as they are in memory, and a Dict column file (either code kind) its codes followed by its dictionary, so loading one gives the encoded vector with nothing decoded (see [Storage](../storage/index.md#columnar-files)). A view or a Gather is written to a column file as its elements (a Gather's in the encoding the writer picks for them); files never hold either. A compressed column file has a format of its own (see [Storage](../storage/index.md)); loading one gives a Stored vector, and saving a Stored vector writes its elements (or copies the compressed file).

#### Bits

A Bits vector is a `RAY_BOOL` vector of `len` rows stored one bit per row. `RAY_BOOL` has no null value (no vector of it holds a null), so Bits has no null plane. Its payload, which starts 64-byte aligned at the end of the header, is:

| Part | Size | Content |
|---|---|---|
| `words` | `ceil(len/64)` × 8 bytes | Bit `r` of the array is row `r`; the bits past `len` are zero |
| `seg_flags` | one byte per segment, padded to 8 | `RAY_SEL_NONE` (0, no row true), `RAY_SEL_ALL` (1, every row true) or `RAY_SEL_MIX` (2) for each segment of 1024 rows (one morsel, 16 words) |
| `seg_popcnt` | two bytes per segment, padded to 8 | The number of true rows in each segment |

The header's `stat_lo` holds the number of true rows. Sizes are computed from this layout, never from `len` × 1 byte: a 1,000,000-row Bits vector holds 125,000 bytes of words. The segment flags are those of the selection bitmap, so a reader skips a `NONE` segment and takes an `ALL` one whole without looking at its bits.

**Producers.** Every operation that produces a boolean vector produces Bits, whatever its length (an atom result stays an atom): the comparisons `==`, `!=`, `<`, `<=`, `>`, `>=` over numbers, temporals, symbols, strings and guids; `not`, `and` and `or`; `in` and `not-in`; `within`; `like`; `nil?`; a `map` whose function answers booleans; and a boolean column a query projects (`select {x: (> a 5) ...}`) or an `update` writes. CSV import parses a boolean column straight into Bits. Each producer packs its rows inside the loop that computes them, one block of rows at a time while it is still in cache, never a byte vector followed by a second packing pass. A predicate a query evaluates only to pick rows (a `where:` clause, a fused filter) is never handed to the user and keeps its internal one-byte-per-row form. A splayed or parted boolean column is saved and loads as Bits (unless saved with `{encode: false}`).

**Consumers.** The builtins that know the encoding read the bits in place and decode nothing: `sum`, `avg`, `min`, `max`, `all`, `any` (from the true-row count), `count`, `type`, `first`, `last`, `at` (a bit test, or a gather into Bits), `not`, `and`, `or`, `==` and `!=` between booleans (word operations, `NONE` and `ALL` segments short-circuit), `where` (`ALL` segments as runs), `filter`, `take`, `drop`, `reverse` and `concat` (Bits results), `distinct` (at most two values), `asc`, `desc`, `iasc`, `idesc` and `group` (a counting sort from the true count), `as` to a number type (unpacked straight into the target), `ser` (the wire format is unchanged: the bits unpack straight into the buffer), display, and saving a column (written as its bits; as bytes, a block at a time, with `{encode: false}`). Inside the query engine a Bits column is read one morsel at a time: the scan unpacks just the morsel's rows into a scratch buffer (decode on entry, see [Pipeline](../architecture/pipeline.md)), so aggregates, group keys, sorts and expressions over a Bits column decode nothing whole. Any other reader calls `ray_data()`, which decodes the vector to one byte per row once, publishes the decode in the vector's sidecar and keeps it for the vector's lifetime, as for a Stored vector; `.sys.decodes` counts those decodes. A write never happens in place: `ray_cow` gives a plain one-byte-per-row copy. A slice (`ray_vec_slice`) is a Bits copy of the window rather than a view, so the slice keeps reading in place.

`.sys.enc` names a value's encoding and `.sys.encode x 'bits` gives a Bits copy of a boolean vector (see [.sys](../namespaces/sys.md)). A column file holds Bits as they are in memory: the bit words and summaries after the header, the true-row count in `stat_lo`.

#### Range and Const

A Range vector is an integer sequence held as two numbers: row `i` is `start + i * step`, with `start` in `op_a` and `step` in `op_b`. It holds `RAY_U8`, `RAY_I16`, `RAY_I32`, `RAY_I64`, `RAY_DATE`, `RAY_TIME` and `RAY_TIMESTAMP`; the step is never zero and may be negative; every row fits the type and none is its null value, so a Range has no nulls. A Const vector is `len` copies of one value, whose element bytes sit in `op_a` (a 16-byte `RAY_GUID` spills into `op_b`). It holds every fixed-width type except `RAY_BOOL` (a constant boolean vector is Bits): numbers, temporals, durations, guids and symbols (at 8 bytes, a cell of the vector's symbol domain: a runtime symbol id for one made in memory, the symbol's position in the table's symfile for a column loaded from a splayed or parted table). A null value makes a null vector: `RAY_ATTR_HAS_NULLS` is set exactly then. Neither has a payload: the 64-byte header is the whole vector, so `(til 100000000)` takes 64 bytes rather than 800 MB. The header's statistics hold the minimum and maximum (`stat_lo` / `stat_hi`; the value itself for a Const of an integer type); a Range's order is the sign of its step (`RAY_ATTR_SORTED` stays the verified marker `.attr.set` sets, and is not set).

**Producers.** `til` returns a Range (`(til 0)` an empty plain vector), and so does `where` of a boolean vector whose true rows form one run (found from the first and last nonzero words: `(where (> (til n) k))` is a Range of positions, never n positions written). `take` of an atom returns a Const (a boolean atom gives Bits, a string a string), as does `take` of a one-element vector to more rows and a query projection or grouped column that is one literal for every row (`select {one: 1 ...}`). Arithmetic keeps the encoding where the answer follows from it: `+`, `-` and `*` of a Range with an integer atom, an integer Const or another Range (`+` and `-` only) give a Range, and `neg` of a Range gives one; the result type is the one the element-wise kernels give (the wider of two integer types; a `DATE`, `TIME` or `TIMESTAMP` kept where the kernels keep it), decided from the operand types alone, so a 10-row Range costs no more per call than a plain 10-row vector. Comparisons of Ranges and integer Consts with each other or with an atom give Bits, a run of rows. Any other element-wise operation on Consts and atoms gives a Const of its one answer from 4,096 rows on (shorter ones take the plain kernels). A result that would leave its type or reach its null value is computed row by row instead, as for a plain vector. `reverse`, `take`, `drop` and slices of a Range or Const stay Range or Const, and so do `asc`, `desc` and `distinct`; `iasc` and `idesc` of either give a Range of positions; `as` between integer widths keeps a Range whose rows fit and casts a Const's one value; `concat` of two pieces of one sequence or one value is one Range or Const. Every producer decides from the operands' headers, never from a second pass over rows it wrote.

**Consumers.** The builtins that know the encodings answer from the header: `sum`, `avg`, `min`, `max`, `first`, `last`, `count` and `distinct` (closed forms: the sum of a Range is `n * start + step * n * (n - 1) / 2`, exact in 128 bits and wrapped as the row loop wraps); `at` (a row computed, a gather of a Range's rows computed, a Const gathered as a Const) and `find` (a Range divides); a comparison of a Range with an atom (`<`, `<=`, `>`, `>=`, `==`, `!=`), whose matching rows form one run, written into Bits a word at a time with no per-row loop; `where` of such a comparison; `asc`, `desc`, `iasc`, `idesc`; `ser` (the wire format is unchanged: the rows are generated straight into the buffer), display and element access (one row computed, never a decode), and saving a column (the header alone: the file is 64 bytes; plain rows, a block at a time, with `{encode: false}`). `at` of a vector by a Range of positions that steps by one and stays inside the vector is a view of that window. A `count distinct` per group over a Range is each group's row count (over a Const, 1); a sortedness check decides a Range key by its step's sign and drops a Const key; chunk zones of a Range or Const column are computed from the header; a window, a cast to a float, a top-k sort and a group gather read a Range or Const through rows generated as they are needed or a plain copy made for that one operation, never through a pinned decode. Inside the query engine a Range or Const column is read one morsel at a time: the morsel iterator and the column scans generate just the rows asked for (decode on entry, see [Pipeline](../architecture/pipeline.md)), so filters, aggregates, group keys, sorts and expressions over such a column decode nothing whole. Any other reader calls `ray_data()`, which generates the vector once, publishes the plain rows in the vector's sidecar and keeps them for the vector's lifetime, as for a Stored vector; `.sys.decodes` counts those decodes per encoding. A write never happens in place: `ray_cow` gives a plain copy.

`.sys.encode x 'range` and `.sys.encode x 'const` give a Range or Const copy of a vector whose rows allow it. A column file holds a Range or Const as its 64-byte header alone; the wire never holds them and carries the plain rows.

#### Packed

A Packed vector is an integer vector stored as narrow unsigned lanes over a base: row `i` is `base + lane[i]`, with `base` in `op_b`. The low two bits of `enc` give the lane width: `RAY_VENC_PACKED8` (`0x54`), `RAY_VENC_PACKED16` (`0x55`) and `RAY_VENC_PACKED32` (`0x56`) hold 1, 2 and 4-byte lanes (`ray_is_packed(v)` tests all three). It holds `RAY_I16`, `RAY_I32`, `RAY_I64`, `RAY_DATE`, `RAY_TIME` and `RAY_TIMESTAMP`, always with lanes narrower than the type's elements (an `I16` only in 1-byte lanes, an `I32`, `DATE` or `TIME` in 1 or 2-byte lanes). The all-ones lane (`0xFF`, `0xFFFF`, `0xFFFFFFFF`) is null, so a lane holds values up to its maximum minus one: a 1-byte lane spans 255 values. The payload is the lanes, owned: a 100,000,000-row `I64` vector of values in `0 .. 9` takes 100 MB instead of 800 MB. The header's `stat_lo` / `stat_hi` bound the non-null rows (exact or wider, never narrower; `base` is at most `stat_lo`), and `RAY_ATTR_HAS_NULLS` is set when a null row may be present. Sizes are computed from the lanes, never from `len` × the element width.

**Producers.** `rand n k` with an integer `k` returns Packed at the narrowest lane that holds `0 .. k - 1` (1-byte lanes up to `k = 255`, 2-byte up to 65,535, 4-byte past that), its lanes written by the generator itself and its stats `[0, k - 1]`. Operations on Packed keep it where the answer follows from the lanes and the stats: `+` and `-` of a constant move the base (the lanes are copied as they are); `div`, `%` and `xbar` by a positive constant give new lanes over the bounds of the answers; `deltas` gives lanes over `[-span, span]`; `as` to another integer width that holds every row keeps the lanes; `reverse`, `take`, `drop`, slices, gathers by position (`at`, filters, sorts of a table), `asc`, `desc` and `distinct` keep the lanes, and `concat` of two Packed vectors rebases both onto one base when a lane still holds them (a Packed vector and a shorter plain one, an append, give Packed over the bounds of both); `neg` and `abs` rewrite the lanes over the moved bounds. A result whose values leave the type, or whose type has no narrower lane, is computed row by row instead, as for a plain vector. The result type is the one the element-wise kernels give (decided on a two-row sample of the operand's bounds).

Results whose bounds the producer knows before it writes them come out Packed as well, the lanes written in the producing loop itself (never a plain result re-encoded by a second pass), with stats filled:

- **Positions.** `where` (Packed over the first true row, the width from the last, both found from the mask's ends; a Range for one run of rows), `iasc` and `idesc` (narrowed in the sort's own copy-out, or written as lanes by a Packed key's counting sort), `rank`, each group's rows from `group` (over the group's first row, when the rows are laid out by the parallel grouping or the key is Bits or Packed), `find` with a vector of needles (a miss is a null lane), and `bin` / `binr` with a vector of values. The width comes from the length searched: up to 255 rows take 1-byte lanes, up to 65,535 2-byte, beyond that 4-byte.
- **Clock and calendar parts.** `.yyyy`, `.mm`, `.dd`, `.hh`, `.minute`, `.ss`, `.dow`, `.doy` (and the functions of those names) are bounded by definition: 1-byte lanes for all but the day of year (2-byte) and the year, whose bounds are the years of the input's bounds (its stats, or its type's range: 2-byte lanes for a `TIMESTAMP`, 4-byte for a `DATE`). A projected part in a `select` is Packed too.
- **String lengths.** `strlen` of a `STR` vector: every length lies under its pool's size.
- **Aggregates of a group handed to the user.** In a `select ... by:` whose result is returned, `count` per group is Packed (each count lies in `[0, rows]`), and `sum`, `min`, `max`, `first` and `last` of a Packed, Range or Const input are Packed over its bounds (`sum` over the rows times them). A group consumed by a later step of the same query, a sort or a filter, keeps plain columns.
- **Select columns.** A projected Packed column stays Packed (the lanes gathered for a `where:`), and `+` / `-` / `div` / `%` of a Packed column and a constant keep Packed in a projection as they do outside one. Group keys and `first` / `last` winners of a Packed column are gathered as lanes.
- **Casts.** `as` to a wider integer type keeps the input's encoding (Packed lanes, a Range, a Const).

A plain input carries no stats, so where the bound would need a pass over it (the sum of plain integers, `count` of each element of a list, the lengths of symbols) the result stays plain.

**Consumers.** The builtins that know the encoding read the lanes and decode nothing: `sum` and `avg` (the lanes summed, plus `base` × the non-null count, exact in 128 bits), `min` and `max` (one pass over the lanes; a column mapped from a file with its chunk zone answers all four from the zone, a pass over its chunks), `med`, `var` and `dev` (the lanes widened into their own scratch), `first`, `last`, `count`; comparisons with an atom (`<`, `<=`, `>`, `>=`, `==`, `!=`), which translate the atom into lane space once and test each lane against a lane range, packing Bits as they go, and answer all-true or all-false Bits from the stats alone when the atom lies outside them (a null row is below every value and equal to a null atom, as for the plain vector); `within` and `in` with a small list of integers (a table over 1 and 2-byte lanes); `asc`, `desc`, `iasc` and `idesc` (a counting sort over 1 and 2-byte lanes, two 16-bit radix passes over 4-byte lanes; nulls first ascending, last descending, ties in row order); `distinct` and `group` (over 1 and 2-byte lanes each lane its own slot; `distinct` over 4-byte lanes a bitmap of the lanes present when the span is below 2^27; past that span, and `group` over 4-byte lanes on a pool of four or more workers, the parallel kernels read a plain copy made for that call, widened across the pool, and drop it after, or the vector's pinned decode when it already has one; on a smaller pool `group` maps the lanes in place); `top` and `bot` (order-preserving keys from the lanes); `bin` and `binr` (the lanes searched); `except`, `union`, `sect`, `find` and `in` against a Packed set (the hash sets hash and compare rows from the lanes); the running scans `sums`, `prds`, `maxs`, `mins`, `avgs`, `scan` with `+` or `*`, `msum` and the moving windows, and `differ` (rows read from the lanes one at a time or a block at a time); `ser` (the wire format is unchanged: the rows are generated straight into the buffer), display, element access and saving a column (written as its lanes). Inside the query engine a Packed column is read one morsel at a time: the morsel iterator and the column scans decode just the rows asked for, so filters, aggregates, group keys, sorts and expressions over it decode nothing whole; a window, a cast to a non-integer type and a few whole-column strategies read it through a plain copy made for that one operation. Any other reader calls `ray_data()`, which decodes the vector once and pins the decode in its sidecar, as for a Stored vector; `.sys.decodes` counts those decodes under `packed`. A write never happens in place: `ray_cow` gives a plain copy.

`.sys.encode x 'packed` gives a Packed copy of a vector at the narrowest lanes its values admit. A column file holds Packed as it is in memory: the lanes after the header, the base and bounds in it; the wire never holds Packed and carries the plain rows.

#### Dict

A Dict vector holds a column of few distinct values as narrow codes into a dictionary: row `i` is `dict[code[i]]`. The dictionary sits in `op_a`: a plain vector of the type holding the distinct non-null values in strictly ascending order (symbols by their bytes, the order `<` and `asc` give them), shared by reference between the vectors made from one another (one reference each). The low two bits of `enc` give the code width: `RAY_VENC_DICT8` (`0x58`), `RAY_VENC_DICT16` (`0x59`) and `RAY_VENC_DICT32` (`0x5A`) hold 1, 2 and 4-byte codes (`ray_is_vdict(v)` tests all three), always narrower than the type's elements. It holds `RAY_F32`, `RAY_F64`, `RAY_I16`, `RAY_I32`, `RAY_I64`, `RAY_DATE`, `RAY_TIME`, `RAY_TIMESTAMP`, `RAY_SYM` and `RAY_STR`. The all-ones code is null, so a dictionary holds at most 255, 65,535 or 4,294,967,294 values. Code order is value order and code equality is value equality: a float dictionary never holds both zeros, nor a NaN (a null row is the null code, written back as the type's null). A symbol Dict's dictionary holds cells of its symbol domain (`ctx` holds the domain, as for a plain symbol vector): a column loaded from a splayed or parted table keeps the positions of its symbols in the table's symfile, as its plain form would, and one made in memory runtime symbol ids. A string Dict's dictionary is a plain string vector of the distinct non-empty strings sorted by their bytes, with a pool of its own that the Dict shares in `ctx`, so each row is the dictionary's 16-byte descriptor read over the Dict's pool; the empty string (a string vector's null) is the null code. The payload is the codes, owned: a 9,400,000-row `F32` price column of 9,000 distinct values takes 18.8 MB of 2-byte codes and 36 KB of dictionary instead of 37.6 MB, and a symbol column of 89 symbols over a symfile of 385 takes one byte a row rather than the two its plain codes need. The header's `stat_lo` / `stat_hi` (`stat_flo` / `stat_fhi` for floats) hold the dictionary's first and last values, bounds of the non-null rows; `RAY_ATTR_HAS_NULLS` is set when a null row may be present.

**Producers.** A splayed or parted save writes a column of few distinct values as Dict (see [Storage](../storage/index.md#splayed-tables)), and a load maps the codes and copies the dictionary to the heap. In memory, the gathers keep the codes over the same dictionary: `at` and other gathers by position, filters (`where:` in a `select`, `filter`), sorts of a table (`xasc`, `xdesc`) and of a vector (`asc`, `desc`), `reverse`, `take`, `drop` and slices, `distinct` and `group` keys, group keys and `first` / `last` winners of a `select ... by:`, the columns an `asof-join` gathers, and `concat` of two pieces over one dictionary. `.sys.encode x 'dict` gives a Dict copy of a vector at the narrowest code width its distinct values admit (a string vector too: its strings hashed by their bytes, sorted, the codes their ranks).

**Consumers.** The builtins that know the encoding read the codes and decode nothing: comparisons with an atom (`<`, `<=`, `>`, `>=`, `==`, `!=`), `within` and `in` answer once per dictionary entry (the plain kernel over the dictionary and one null row) and look each row up by its code, packing Bits as they go; `min` and `max` take the dictionary entry of the smallest and largest code used; `sum` and `avg` of an integer type multiply each value by its code's count (exact in 128 bits, wrapped as the row loop wraps); a float `sum` or `avg` is computed by the plain reduction over rows generated a morsel at a time in row order, so the answer is the same bits as the plain vector's at any worker count; `asc`, `desc`, `iasc` and `idesc` sort the codes (a counting sort over 1 and 2-byte codes, two 16-bit radix passes over 4-byte ones; nulls first ascending, last descending, ties in row order); `distinct` (the codes present, ascending, as the plain kernel orders numbers; symbols in first-occurrence order; a float vector holding a null takes the plain kernel over a copy, since its order depends on the sort's ties) and `group` (each code its own slot, no hashing); `first`, `last`, element access and display (the row looked up); `nil?` and the null scans (the null codes); `ser` (the wire format is unchanged: the rows are generated straight into the buffer); and saving a column (codes and dictionary). Element-wise operations go through the dictionary as well: a unary operation, or one with an atom, is evaluated once over the dictionary and gives a Dict of its answers (the codes remapped in one pass); `if` with a Dict branch and an atom one gives a Dict over the dictionary with the atom added; `in` inside a query answers per dictionary entry. Inside the query engine a Dict column is read one morsel at a time: the morsel iterator and the column scans generate just the rows asked for, the fused expressions and predicates look each row's value up through the dictionary converted once to their lanes (and skip chunks by the column's chunk zone, as for a plain column), and a binary operation of a Dict with another column generates each morsel's rows into its own scratch; so filters, aggregates, group keys and expressions over it decode nothing whole. A `grouped` or `parted` attribute set on a Dict column is built over a plain copy made for the build and attached to the Dict, which keeps its codes (the index is keyed on the cells, which its probes use); the index-slice grouping of a `select ... by:` over such a column makes each task's rows of its Dict aggregate inputs in the task's scratch (a float or paired input through the dictionary converted to doubles), and an `asof-join` reads an indexed Dict key through its index and other encoded keys through a plain copy made for the join. A few whole-column strategies read a plain copy made across the pool for that one operation (a symbol one at the width its domain needs). A string Dict answers the string builtins once per dictionary entry too: `like` (the pattern over the dictionary, Bits by code), `strlen`, `upper`, `lower` and `as` (a Dict of the answers), comparisons, `in`, `min` / `max`, sorts, `distinct`, `group` and `count` of `distinct` by code, element access, display and `ser` through the dictionary's descriptors. Any other reader calls `ray_data()`, which decodes the vector once and pins the decode in its sidecar (a symbol one at 8 bytes, a string one as descriptors over the dictionary's pool), as for a Stored vector; `.sys.decodes` counts those decodes under `dict` (a table sort keyed on a string Dict is one). A write never happens in place: `ray_cow` gives a plain copy (a symbol one at the width its domain's cells need, as a plain loaded column).

A column file holds a Dict as its codes after the header, then its dictionary from the next 8-byte boundary (a symbol column's as 8-byte positions in the table's symfile), the dictionary's size in `op_b`; the wire never holds Dict and carries the plain rows.

#### Gather

A Gather vector is the rows of another vector at a vector of positions: row `i` is `source[pos[i]]`, with the source in `op_a` and the positions in `op_b`, one reference held on each, and no payload of its own. Its type is the source's: `RAY_F32`, `RAY_F64`, `RAY_I16`, `RAY_I32`, `RAY_I64`, `RAY_DATE`, `RAY_TIME`, `RAY_TIMESTAMP`, `RAY_SYM` (whose rows are cells of the source's symbol domain, which the Gather shares) or `RAY_STR` (whose rows are the source's 16-byte descriptors over the source's pool, which the Gather shares in `ctx`: a filtered string column copies no string bytes). The positions are an `I64` vector in the narrowest encoding the producer finds for free (a Range, Packed lanes over their minimum, plain rows past the widest lane), each inside the source; a null position is a null row (the outer rows of a left or as-of join). The source is a vector in any encoding but Gather (plain, a view, Codes, Range, Const, Packed, Dict, a mapped column, a Stored one read through its pinned decode), so the rows come through the source's encoding and the Gather never copies them: a Gather of a Gather composes the two position vectors when it is made and is one level deep. `RAY_ATTR_HAS_NULLS` is the source's hint (or set by null positions); the statistics are unused. A filter, a join side or a sort hands out one positions vector shared by every column it gathers, so a table of Gathers costs one positions vector, not a copy of each column.

**Producers, and when they choose a Gather.** The rows of a column a producer did not compute come out as a Gather when that is cheaper than a copy, and as before otherwise: `select ... where:` (the projected table of a filtered select, `ray_execute`'s final compaction), the output columns of `inner-join`, `left-join` and `asof-join` (each side over its own positions; a side whose rows all come out in order is the column itself), `at` with a vector of positions (when every position is in range), `asc` and `desc` of a Gather (permuted positions over the same source), `reverse`, `take` within its length and the slices of a Gather (the positions reversed or windowed), and the sorts and filters of a table of Gathers (the positions composed). The policy (`ray_gather_want`, `vec/gather.h`): at least 4,096 rows (`RAY_GATHER_MIN_ROWS`); a source row of at least 2 bytes where it lives (a 1-byte lane, code or `RAY_SYM` cell copies cheaper than it reads through positions; a Range or Const source always qualifies); no `RAY_BOOL` (Bits is an eighth of a byte a row), `RAY_GUID`, list or parted column; and at least an eighth of the source's rows (`RAY_GATHER_KEEP_RATIO`). The last rule is the lifetime rule: a Gather keeps its whole source alive, so a ten-row answer over a gigabyte column is compacted rather than pinning the column, and a Gather can keep alive at most eight times its own row count. A filtered select also requires the source to outlive the query (a column of a stored or shared table, or a mapped one): a projection computed for the select is compacted, since a Gather would keep all its rows, unless the selection keeps all but an eighth of them; then the compacted copy would be the projection again, alive beside it while it is made, and the Gather over the projection costs no more than the copy would. Positions that are one ascending run give a view of the source (or the Range / Packed / Dict / Delta window), a Const source a Const. A compacted column keeps its source's encoding where it has one (Packed lanes, Dict codes over the shared dictionary, Bits, a Const, a narrow `RAY_SYM` width), read from the positions in one pass across the pool; a Delta source compacts into plain rows (a select's result is read once or twice, and rebuilding blocks from scattered rows costs a second pass over them).

**Consumers.** Readers that know the encoding read the rows through the positions and decode nothing whole: the morsel iterator and the column scans generate each morsel's rows into scratch (decode on entry, `vec/fill.h` dispatches Gather with Range, Const, Packed and Dict), so reductions (`sum`, `avg`, `min`, `max`, `count`, `first`, `last`, `wavg`), group keys and aggregate inputs, compiled expressions and comparisons (Bits over the Gather's rows) never materialise the column; `at`, `take`, `reverse`, slices and gathers make new Gathers over composed positions; display, `ser` and element access generate the rows they print or send. `xbar` by a positive constant of a Gather over a Delta or Packed column buckets the source in its own encoding and gathers the buckets at the same positions (a Gather out, no rows copied). The whole-vector kernels (the sort permutation behind `asc`, `desc`, `iasc`, `idesc`, `rank` and `xasc`, `distinct`, `group`, `in`, `med`, `dev`, `var`, `xbar` of any other Gather, `as`, `sums`, `deltas`, `count` of `distinct`, the key columns of an equi-join, symbol comparisons) read a plain copy made for the call and released after it, never a pinned decode; a sort releases its key copies once the order is known. Saving a Gather writes its rows, decoded for the write, in the encoding the writer picks for them (see [Storage](../storage/index.md#splayed-tables)). Any other reader calls `ray_data()`, which decodes the Gather once and pins the decode in its sidecar as for the other decoding encodings (`.sys.decodes` counts them under `gather`); a write never happens in place: `ray_cow` gives a plain copy.

`.sys.gather x positions` makes a Gather whatever the producers' policy would choose (see [.sys](../namespaces/sys.md#sys-gather)). The wire and column files never hold a Gather; they carry the plain rows.

#### Delta

A Delta vector holds an integer column whose neighbouring rows lie close together, above all a time column after a sort by time (or by symbol, then time), as a frame of reference per block of 128 rows: each block has a base (its least non-null row) and stores its rows as unsigned lanes `row - base` of the least width, 0 to 8 bytes, whose all-ones value is above the block's span; the all-ones lane is null, and a block of one value with no null has width 0 and no lanes. It holds `RAY_I32`, `RAY_I64`, `RAY_DATE`, `RAY_TIME` and `RAY_TIMESTAMP`. Its payload, after the header:

| Part | Size | Content |
|---|---|---|
| block directory | 16 bytes per block | `base` (8 bytes), then `meta`: the lane width in bits 0-3, flags in bits 4-7 (the block holds a null; its rows ascend; its first row is at least the previous block's last), the byte offset of its lanes in bits 8-47, the block's step in bits 48-63 (0 means 1) |
| lanes | the sum over blocks of rows × width | each block's lanes, little-endian |
| pad | 8 bytes | so that a lane is read as one unaligned 8-byte word, masked to its width |

A block's step is the greatest common divisor of its rows' offsets from its base when dividing by it narrows the lanes (round lots of 100: offsets 0 to 9900 become lanes 0 to 99, one byte), capped to 16 bits (a larger divisor is replaced by its largest divisor under 2^16, then a power of ten or two); a block holds `(row - base) / step`. Blocks need not be sorted: the base is the block's minimum, so an unsorted integer column whose blocks span little is a Delta too, and one outlier widens only its own block. Row `i` is one directory load and one lane load (and a multiply by the step), with no running sum: any row, any window and any block are read directly, which keeps random access (a gather, a binary search, a group's rows) as cheap as the morsel scans. `stat_lo` / `stat_hi` hold the exact minimum and maximum of the non-null rows; `op_a` holds the order flags: ascending (every row at least the one before, a null counting as the least value, the order `asc` gives) is exact, proven by the producer in the pass that writes the rows; `op_b` holds the lane bytes. Sizes come from this layout: a 9.4-million-row time column of nanoseconds sorted by time takes about 4 bytes a row (38.6 MB instead of 75 MB), sorted by symbol then time about 4.6 (43 MB); a sequence number sorted by symbol about 2.3 bytes instead of 4.

A slice of a Delta (`take`, `drop`, a run of rows, a parted segment) is a window: a header that holds no rows, its parent in `ctx` (one reference), the parent block it starts at in `op_b` and the rows it skips in that block in `op_a`. Its order, bounds and null hint come from the block flags and its edge rows, so a window costs a header, never a copy; it keeps its whole parent alive, as a view does.

**Producers.** A sort writes its key column as Delta straight from its sorted keys when that saves a quarter of the rows: `asc` and `desc` of an integer or temporal vector and the key column of `xasc` / `xdesc` on one key (decoded a block at a time from the sorted radix keys, never a plain column first). A Delta column of a sorted table is gathered into a new Delta while its rows still compress (a time column sorted by symbol, then time), built straight from the gather with each row read once (runs of 16 blocks buffered, their lanes kept until the directory places them; when the result would not save a quarter of the rows, those lanes give plain rows without a second read). A filtered table (`select ... where:`) treats a Delta column as any other: a Gather over it when the Gather policy holds, a window for one run of rows, plain rows for a short result. `+` and `-` of a constant move the bases; `xbar` and `div` by a positive constant map the rows block by block into a Delta (they keep the order), in a select's projection and a computed group key too (an `xbar` of a time column there is a Delta of the buckets, or a Gather over one for a filtered table, not a full-length column). The column writer picks Delta for an `I32`, `I64` or temporal column when its blocks are smaller than the Dict codes, the Packed lanes and three quarters of the rows (see [Storage](../storage/index.md#columnar-files)). Below 4096 rows, or above three quarters of the plain size, a producer writes plain rows. A sort's key column also carries the verified `sorted` attribute, as a plain one does; the writer persists it and never adds it.

**Consumers.** The builtins that know the encoding read the blocks in place and decode nothing: `min` and `max` (the stats), `first` and `last`, `sum` and `avg` (per block, the lanes plus base × count, exact in 128 bits); comparisons with an atom and `within` decide whole blocks from their bounds and test the lanes of the rest, and on an ascending Delta are two binary searches (over the blocks, then one block's lanes) written into Bits as runs; `bin` / `binr` of ascending values over ascending bounds answer by one search per bound; `find` on an ascending hay searches it; a filter on a sorted Delta column (`select ... where: (< time t)`) is a contiguous run found by search; `asof-join` reads a Delta time key in place, so a probe touches only the rows it searches: on an ascending key the binary search over an indexed symbol's rows reads the block directory and only the block where the answer lies reads its lanes, a contiguous (parted) slice is searched over its blocks' first rows then one block's lanes, and the checks that the time ascends (over the whole key, or within each probed slice) come from the exact order flag and the per-block flags; `asc`, `iasc` and `rank` of an ascending Delta are closed forms (itself, a Range of positions), and a table sort whose key is one is the table itself. The morsel iterator, the column scans, compiled expressions, group keys and aggregate inputs generate each morsel's rows a block at a time (`vec/fill.h`), and `at`, gathers and display read rows by their two loads. Whole-vector kernels that read every row in another order (hash-based `distinct`, `group`, `in`, sorts of an unsorted Delta, joins on a Delta key, the running scans) read a plain copy made for the call, never a pinned decode (`prior` with a comparison reads the rows a chunk at a time); `ray_data` on a Delta decodes and pins it, counted by `.sys.decodes`. A write yields a plain copy.

`.sys.encode x 'delta` gives a Delta copy of a vector of a type it holds. A column file holds a Delta as it is in memory (a window compacted to blocks of its own first); the wire never holds Delta and carries the plain rows.

#### Dict with sub-byte codes

A Dict of at most 16 values may hold its codes as 1, 2 or 4 bits (`RAY_VENC_DICTB1`, `2`, `4`), packed little-endian in 64-bit words (a code never straddles a word; the payload is whole words), over the same sorted, shared dictionary a byte-code Dict has. The null is the code equal to the dictionary's size, so a column without nulls spends every code on a value: two symbols take one bit a row (a 5-million-row buy/sell column 0.63 MB instead of 5 MB), four values two bits, sixteen four bits, or one, three and fifteen values with a null. `.sys.enc` reports it as `'dict`; `.sys.encode x 'dictb` makes one (a type error past 16 values, 15 with a null), and its decodes count as `dict`.

**Producers.** The column writer (numeric and `SYM` columns alike) when the codes and dictionary are its smallest layout; gathers and slices of one (`take`, `select ... where:`, a sort's other columns) keep the sub-byte codes. **Consumers.** Comparisons with an atom, `in`, `within`, `nil?` answer once per code (a 16-entry table) and write Bits; compiled expressions and the fused filter load a register through the dictionary's values code by code; `sum` and `avg` answer from the sum stat (below) and otherwise from code counts; rows, gathers and slices read the codes in place. The other Dict kernels (sorts, `distinct`, `group`, element-wise maps, the group-by keys) run on a byte-code copy made for the call (one byte a row, never the rows), and the morsel readers generate rows (`vec/fill.h`).

#### Runs

A Runs vector holds a sorted or clustered column of few runs (a symbol column of a table sorted by symbol, a flag that changes rarely) as one value per run. It holds `U8`, `I16`, `I32`, `I64`, the temporals, `F32`, `F64` and `SYM` (a symbol's values are cells of the vector's domain, as a Dict's are). Its payload is the runs' exclusive end rows (8 bytes each, ascending, the last one `len`) followed by the runs' values as the type's elements, padded to 8 bytes; `op_a` holds the number of runs (bits 0-47) and the order flag (bit 48: the run values strictly ascend in the type's order, a null first, a symbol by its string: every value is one run and the vector is sorted); `op_b` the sum stat; `stat_lo` / `stat_hi` the exact bounds of the non-null values. Row `i` is a binary search over the ends; a sequential reader walks the runs. A 5-million-row column of 400 sorted symbols takes 6.4 KB.

**Producers.** The column writer, when the runs (16 bytes each for 8-byte values) are its smallest layout, and for a symbol column only when they are four times smaller than the next best (a row costs a search); a table sort's leading key when the sorted rows fall in at most one run per 64 rows (`xasc t ['sym 'time]` gives the symbol column as Runs); slices, `take`, and gathers of ascending positions (a filtered table's column) keep Runs; element-wise maps keep the runs. **Consumers.** Comparisons with an atom, `in`, `within` and `nil?` evaluate the plain kernel once per run value and write Bits as whole runs; `sum` / `avg` / `min` / `max` / `first` / `last` read the runs; `distinct` reads the values (an ascending vector's values are its answer); `group` makes a group per value with its rows as ranges; `differ` marks the run starts; `iasc` / `asc` / `rank` and a table sort keyed on an ascending Runs (followed by at most a key ascending over the whole table) are closed forms or the input itself. Gathers in any other order, join and window keys and the remaining Dict kernels read a byte-code Dict made from the run values in one sequential pass (one or two bytes a row); indexes attached to it (`.attr.set 'parted`) are built over that Dict. The morsel readers generate rows (`vec/fill.h`); `ray_data` decodes and pins, counted as `runs` by `.sys.decodes`. A write yields a plain copy. `.sys.encode x 'runs` makes one.

#### Sum stat

An integer Packed, Dict (either code kind), Runs or Delta vector may carry the exact sum of its non-null rows, recorded by the producer that writes every row when the total fits an `I64` without overflow (the column writer's pass, a Dict build, a Delta build, a Runs seal): Packed in `op_a`, Dict in `op_b` (a Dict file keeps its dictionary size in `op_b` and the sum in the `ctx` word on disk), Runs in `op_b`, Delta in the 8-byte tail pad flagged in `op_a`. `sum` then answers in O(1), and `avg` too when the vector has no null hint (its non-null count is its length); a sum of exactly 0 is simply not recorded. Producers that derive one encoded vector from another start without it unless they compute the new sum exactly.

## Type Casting

The `as` function converts between types. Pass the target type as a symbol and the value to cast:

```lisp
; Integer vector to float
ray> (as 'F64 [1 2 3])
[1.0 2.0 3.0]

; Integer to string
ray> (as 'STR 42)
"42"

; Float to integer (truncates)
ray> (as 'I64 [1.5 2.7 3.9])
[1 2 3]

; Date from string
ray> (as 'DATE "2024.01.15")
2024.01.15
```

### Supported Casts

| From | To | Notes |
|---|---|---|
| Any numeric | Any numeric | Widening is lossless; narrowing truncates; F64 → F32 saturates past the F32 range |
| BOOL | I64, F64 | `true` → 1, `false` → 0 |
| I64, F64 | BOOL | Non-zero → `true` |
| Any scalar | STR | Formatted string representation |
| STR | I64, F32, F64, DATE, TIME, TIMESTAMP | Parsed from standard format |
| STR | GUID | The form `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx`, hex digits of either case; the empty string is `0Ng`, any other text a `domain` error. A STR vector casts each string as the atom cast does |
| SYM | STR | Resolves interned string |
| STR | SYM | Interns the string |
| DATE, TIME, TIMESTAMP | Any numeric | The integer it holds (days, milliseconds, nanoseconds), narrowed as an integer is; an atom casts as a vector does |
| DATE | TIMESTAMP | Midnight on that date; `0Nd` is `0Np`. A date whose nanoseconds do not fit `int64` (outside about 1708 to 2292) saturates to the largest or smallest timestamp, never the null; an atom casts as a vector does |
| TIMESTAMP | DATE | Truncates to day |
| Any typed vector | LIST | Boxes each cell into an atom (`(as 'LIST [1 2])` is a two-item `LIST` of `i64` atoms); null cells stay typed null atoms. A `LIST` is returned unchanged; an atom, dict or table is a `type` error. In a query it reads the whole column on every route: `select` boxes the column (the rows a `where:` keeps), `select ... by:` each group, `update` the whole column (`update ... where:` is a `type` error); see the [casting guide](../guides/types.md#as-function) |

## Temporal Types

Rayforce has three temporal types with different precision and epoch conventions:

### RAY_DATE

Stored as a 32-bit signed integer counting **days since 2000.01.01**. This gives a range of roughly 5.8 million years in either direction. A result past that range keeps its low 32 bits, the same for an atom and for a vector cell.

```lisp
ray> 2024.01.15
2024.01.15

; Arithmetic works in days
ray> (+ 2024.01.15 30)
2024.02.14
```

### RAY_TIME

Stored as a 32-bit signed integer counting **milliseconds since midnight**. A time of day uses 0 to 86,399,999 ms, but values past 24 hours and negative values are valid, up to about ±596 hours (±2^31 ms). A result of integer arithmetic past that range keeps its low 32 bits, the same for an atom and for a vector cell: `(* 25 24:00:00.000)` is `-593:02:47.296`. A time is a point in the day: the difference of two times is a TIMESPAN, a time plus or minus a TIMESPAN is a time (null past that range), and two times do not add.

```lisp
ray> 09:30:00.000
09:30:00.000

; Arithmetic works in milliseconds
ray> (+ 09:30:00.000 60000)
09:31:00.000
```

### RAY_TIMESTAMP

Stored as a 64-bit signed integer counting **nanoseconds since 2000-01-01** (the Rayforce epoch — matches the CSV loader's parser and the runtime's arithmetic lifts). Nanosecond precision covers roughly the range 1708 through 2292.

```lisp
ray> 2024.01.15D09:30:00.000000000
2024.01.15D09:30:00.000000000
```

## Symbols (RAY_SYM)

Symbols are dictionary-encoded strings. Each unique string is interned once in a global symbol table and assigned an integer ID. Vectors of symbols store only these compact IDs, making them extremely space-efficient for categorical data.

### Adaptive Width

Symbol vectors automatically choose the narrowest integer width needed:

- **8-bit** — up to 255 unique symbols
- **16-bit** — up to 65,535 unique symbols
- **32-bit** — up to ~4 billion unique symbols
- **64-bit** — unlimited

```lisp
; Symbol literal (tick prefix)
ray> 'AAPL
'AAPL

; Symbol vector (auto-detected from unquoted identifiers)
ray> [AAPL GOOG MSFT AAPL GOOG]
[AAPL GOOG MSFT AAPL GOOG]
```

### Ordered Symbol Files

A symbol column loaded from a splayed or parted table holds positions in a symbol file (its domain) rather than runtime ids. A symbol file that a save creates holds its vocabulary in string order (bytes, a shorter string first on a common prefix: the order `<` and `asc` give symbols), and its header records how many leading positions are in that order: the 8-byte count word holds the count in its low 32 bits and that ordered prefix in its high 32 (positions are permanent, so later appends leave the prefix as it was; a symbol appended past it is compared by its bytes). Over an ordered prefix two positions compare as integers, so the ordered consumers read the codes and no strings: `asc`, `desc`, `iasc`, `idesc`, `xasc` and the other sort keys, `min` and `max` (also per group in a `select ... by:`), the top-k of a `select ... asc: ... take:`, and comparisons with a symbol or string (`<`, `<=`, `>`, `>=`: two binary searches over the symbol file, then each row by its code); `like` with a prefix pattern (`"lit*"`) is a range of positions found by two binary searches. A column whose symbol file is its own vocabulary (a symbol file of its own, below) answers a per-symbol question once per entry of that file, in position order: `like` on a whole column reads the file front to back (`*lit*` searched across the records' bytes, each hit mapped to the entry it falls in), and `count` of `distinct` sets a bit per code in a bitmap of the column's vocabulary.

By default (`symfile 'auto`) a splayed save gives each symbol column of more than 65,535 distinct symbols, at most one per two rows, a symbol file of its own (`.<column>.sym`, ordered); the other symbol columns share the table's `.sym`. A column keeps a symbol file of its own once it has one. See [`.db.splayed.set`](../namespaces/db.md#db-splayed-set).

## Strings (RAY_STR)

Variable-length strings use a 16-byte `ray_str_t` element per row. Short strings (12 bytes or fewer) are stored inline. Longer strings are stored in a per-vector pool with a 4-byte prefix cached inline for fast comparison rejection.

### Inline vs Pool Storage

| String Length | Storage | Access |
|---|---|---|
| 0 – 12 bytes | Inline in `ray_str_t` | Direct, no indirection |
| 13+ bytes | Per-vector pool | 4-byte prefix inline + pool offset |

```lisp
; Short string (stored inline)
ray> "hello"
"hello"

; String vector
ray> (list "short" "a longer string here")
```

The empty string is a string vector's null. A string vector can be held as a Dict (codes into a dictionary of its distinct strings, sorted by their bytes, the empty string the null code) or as a Gather (the rows of another string vector at positions); both share the pool their rows' descriptors point into, so no string is copied. See [Physical Encodings](#physical-encodings).

## C API

Atom constructors return a `ray_t*` with the value stored directly in the header:

```c
// Atom constructors
ray_t* b = ray_bool(true);
ray_t* n = ray_i64(42);
ray_t* f = ray_f64(3.14);
ray_t* d = ray_date(8780);    // days since 2000.01.01
ray_t* s = ray_str("hello", 5);
ray_t* y = ray_sym(sym_id);   // interned symbol ID

// Type inspection
ray_type(n);       // -RAY_I64  (negative = atom)
ray_is_atom(n);    // true
ray_is_vec(n);     // false
```

Vector constructors allocate a header plus contiguous element storage:

```c
// Create typed vectors
ray_t* v = ray_vec_new(RAY_I64, 1024);
v = ray_vec_append(v, &(int64_t){42});

// From raw data
int64_t data[] = {1, 2, 3};
ray_t* v2 = ray_vec_from_raw(RAY_I64, data, 3);

// Adaptive-width symbol vector
ray_t* sv = ray_sym_vec_new(RAY_SYM_W8, 1024);  // 8-bit width (enc = RAY_VENC_CODES8)

// String vector
ray_t* strs = ray_vec_new(RAY_STR, 64);
strs = ray_str_vec_append(strs, "hello", 5);
```
