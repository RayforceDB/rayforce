# `.parquet.*` — Parquet input, output and native conversion

Read or query a local Parquet file, process it in batches, convert it to
Rayforce's native splayed or partitioned layout, or write a table out as a
flat Parquet file. The reader, the writer and the Snappy and LZ4 decoders are
implemented in C without third-party library dependencies.

!!! note "Restricted under `-U`"
    All seven functions are restricted for IPC peers under a `-U` server and
    return an `access` error. Querying a previously created lazy descriptor is
    also restricted. Local scripts and the REPL are unaffected.

## Reference

| Function | Arguments | Returns |
| --- | --- | --- |
| [`.parquet.meta`](#parquet-meta) | `path` | Column-chunk metadata table |
| [`.parquet.read`](#parquet-read) | optional projection/options, `path` | Materialized table |
| [`.parquet.scan`](#parquet-scan) | optional options, `path` | Reusable lazy `select` source |
| [`.parquet.each`](#parquet-each) | optional projection/options, `path`, callback | Number of rows delivered |
| [`.parquet.splayed`](#parquet-splayed) | optional types/options, `path`, destination | Imported row count |
| [`.parquet.parted`](#parquet-parted) | optional types/options, `path`, root, table name | Imported row count |
| [`.parquet.write`](#parquet-write) | table, `path`, optional options | Written row count |

Paths are nonempty strings. Type overrides are positional SYM vectors covering
the entire source schema. Supported formats, type conversions, strict fidelity
checks, pruning, and memory limits are described in the
[Parquet storage guide](../guides/storage.md#parquet-input).

## `.parquet.meta` { #parquet-meta }

Read footer metadata without decoding data pages. The returned table has one
row per column chunk, including its row group, type, codec, compressed and
uncompressed sizes, and the presence of statistics or optional indexes. A column the reader
cannot read has one row per row group too, with its reason in `unsupported`.

```lisp
(.parquet.meta "events.parquet")
```

## `.parquet.read` { #parquet-read }

Materialize all columns, a projection vector, or a read configured with
`columns`, `types`, `strict`, and an inclusive signed-integer `range`.

```lisp
(.parquet.read "events.parquet")
(.parquet.read [id text] "events.parquet")
(.parquet.read
  {columns: [text] range: {column: id min: 10 max: 20}}
  "events.parquet")
```

The whole result remains in memory. Typed `SYM` text uses a private dictionary
that remains valid for as long as returned vectors retain it.

Column types: `UINT64` reads as `I64`, and a value above `INT64_MAX`
(including 2^63) fails the read. `DECIMAL` reads as `F64`, the stored integer
divided by 10^scale, on `INT32`, `INT64`, `FIXED_LEN_BYTE_ARRAY` (up to 16
bytes) and `BYTE_ARRAY` columns (up to 38 digits). On a byte array the
big-endian integer is first rounded to the nearest `F64` (ties to even), so the
result is exact only while the unscaled integer is below 2^53.

A column the reader cannot read (nested `LIST`, `MAP` or `STRUCT`, `INT96`, a
`FIXED_LEN_BYTE_ARRAY` that is not a `DECIMAL`) does not make the file
unreadable: a projection, or a query that never names the column, reads the
others, and `.parquet.meta` lists every column, giving the reason in its
`unsupported` column (null for a readable one). Naming such a column, or
reading all columns, fails with `column <name>: <reason>`.

## Encodings and limits { #parquet-encodings }

Value encodings: `PLAIN`, dictionary (including the legacy dictionary tag and
the plain fallback a writer may take within a chunk), RLE-encoded `BOOLEAN`
values, `DELTA_BINARY_PACKED` on `INT32` and `INT64`, and
`DELTA_LENGTH_BYTE_ARRAY` and `DELTA_BYTE_ARRAY` on `BYTE_ARRAY`. A page in any
other value encoding fails the read with `unsupported value encoding`, followed
by the supported list.

Definition levels, dictionary ids and RLE `BOOLEAN` values are RLE/bit-packed
hybrid streams. The final bit-packed run of a page may be padded to its whole
length, any number of 8-value groups past the page's values, as the format
allows: the padding is ignored. A run whose bytes end past the page's data, an
RLE run longer than the values left, a run of no values, or a run after the
page's values are complete fails the read (`excess definition levels`,
`excess dictionary indices`, or an invalid-levels or invalid-index message).

A page decodes to at most 64 MiB. For `DELTA_BYTE_ARRAY` the bound covers the
page's reconstructed total, so a page whose prefix chain would rebuild past it
is refused with `delta byte array page expands past the 64 MiB page limit`, on
`.parquet.read` and on both symbol import paths.

A decoded batch's string pool holds up to 4 GiB. A `SYM` import of
`DELTA_BYTE_ARRAY` values copies each page's reconstructed values into an arena
capped at a sixteenth of the engine's memory budget (`-m` when set, the machine
limit otherwise), never below 1 MiB and never above 4 GiB; a value repeated by
the page's prefix chain is interned from the copy already there. An import that
would grow the arena past its cap fails with `delta byte array expansion exceeds
the memory budget`.

## `.parquet.scan` { #parquet-scan }

Create a descriptor for `select`. Each query reopens the file and infers eligible
projections and predicates. Options are `types` and `strict`; put filters in
the query itself. Creation does not read or validate the file.

```lisp
(set events (.parquet.scan "events.parquet"))
(select {from: events n: (count id)})
(select {from: events text: text where: (within id [10 20])})
```

Simple global aggregates can stream. Grouping, distinct and ordering currently
materialize candidate rows and selected columns before ordinary query execution.

Outside `select`, a verb over rows reads the descriptor as the table it stands
for, as over `.parquet.read` of the file: `take`, `drop`, `at` by any index but a symbol,
`first`, `last`, `filter`, `reverse`, `distinct`, `xasc` and `xdesc` read the
whole file, and `count` answers the row count from the footer. By symbol (`at`,
`key`, `value`) the descriptor is the dict it is.

The descriptor is the dict `{.parquet.source: path}`, with `.parquet.options`
when options are given. These keys belong to the reserved `.parquet` namespace:
a dict of one or two keys that holds `.parquet.source` is a scan descriptor, so
user dicts must not use `.parquet.*` keys.

A call is recognised by the function its head holds, as evaluation resolves
it, never by its spelling: an alias of a builtin (`(set total sum)`) streams,
prunes and projects like the builtin, a parameter or global spelled like a
builtin but holding another function is that function, and a column named
like a builtin (`sum`, `max`) does not hide it.

## `.parquet.each` { #parquet-each }

Call a function with consecutive batches of at most 65,536 rows. Read options
match `.parquet.read`. Callbacks run in source order on the calling thread;
their return values are discarded, and an error stops the scan. The result is
the total number of rows delivered after reader filtering.

```lisp
(.parquet.each [id text] "events.parquet" (fn [batch] (show batch)))
```

Each callback sees one batch: a grouped count inside it is local to that batch.
Retaining batches increases memory use.

## `.parquet.splayed` { #parquet-splayed }

Convert into a new native directory and return the row count. The optional
argument is a type vector or `{types: [...] rows: n strict: true compress: true reproducible: true}`. For example,
a source containing an integer ID and text can be imported as:

```lisp
(.parquet.splayed [I64 SYM] "events.parquet" "/tmp/events-native")
(set events (.db.splayed.get "/tmp/events-native"))
```

## `.parquet.parted` { #parquet-parted }

Convert into `root/<partition-number>/<table-name>`, preserving source row
order. The default maximum partition size is 65,536 rows. `rows` accepts
1 through 1,048,576. A row group larger than `rows` is split into several
partitions; row groups smaller than `rows` are packed together, in order and
across files, into partitions of up to `rows` rows, so many small files do not
leave as many tiny partitions. A pack never crosses the batch of files an import
works on at once (up to 256 files, or 64 partitions' worth of rows), so the
partition count can exceed `total rows / rows` by about one per batch.

```lisp
(.parquet.parted {types: [I64 SYM] rows: 262144}
  "events.parquet" "/tmp/events-db" 'events)
(set events (.db.parted.get "/tmp/events-db" 'events))
```

`.parquet.parted` also takes a list of paths in place of the path. The files
are concatenated in order into one table: partitions continue across the files
(one partition can hold rows of several files),
string columns imported as `SYM` share one vocabulary, and the files must have the
same columns, in order, with the same native types after the import's type
conversions (a column that differs is refused, naming it). This is how the
several files of one export, one per instrument and definition segment, become
a single on-disk table:

```lisp
(.parquet.parted {types: [I16 I32 I64 SYM TIMESTAMP F64 F64 F64 F64 F64] compress: true}
  (list "btc-1.parquet" "btc-2.parquet" "eth-1.parquet") "/tmp/ohlcv-db" 'ohlcv)
```

Both native conversions require an existing parent directory and a new
destination. They write to `<destination>.parquet-partial`, sync the completed
output, and publish it without replacing an existing destination. A failed
import leaves nothing behind: its staging directory is removed with the error,
so the same import can be retried; if it cannot be removed, the error names it.
A staging directory the import did not create (another import's, or one left by
hand) is rejected and kept. Imports do not
support resume or append. Format or conversion failures return `parquet`
errors; argument, I/O, allocation, and cancellation errors also propagate. A
failed allocation returns `oom`, also while the file's metadata, pages or
values are being read, so it is never reported as a bad file.

The options dict also takes `compress`: `true` writes generation-2
(compressed) column files where the column is eligible, `false` (or no
option, since the destination is always new) generation 0. A non-bool
`compress` or a second options dict is a `domain` error. Compressed files keep their chunk zones and persist the same indexes a generation-0 save does, unless a string column's dictionary would make the file larger than the generation-0 one (mostly distinct strings; see `.db.splayed.set` in [Storage](../storage/index.md)): the import writes through the same splayed-table writer as `.db.splayed.set`.
For example:

```lisp
(.parquet.splayed {compress: true} "events.parquet" "/tmp/events-native")
(.parquet.parted {compress: true rows: 262144} "events.parquet" "/tmp/events-db" 'events)
```

`.parquet.splayed` also takes `symfile`: `'column` (the default) gives each
`SYM` column a symbol file of its own, `.<column>.sym` next to the column file,
so a scan of one column (`like`, a grouping that resolves its strings) reads
that column's strings only; `'shared` writes one `.sym` for every `SYM` column.
A string that several columns hold is stored once per column under `'column`.
A join on two such columns matches their strings: when the key rows of both
sides are at most 4096 together, it can intern those rows' strings into the
process's runtime symbol table, where they stay for the life of the process.
Symbol files are written uncompressed under either layout, also with
`compress: true`. `.db.splayed.get` finds the per-column files by themselves.
Any other value is a `domain` error, and `.parquet.parted` refuses `'column`
(its default is `'shared`): every partition of a parted table resolves over
the one root `.sym`. A table imported with per-column files is appended to
without a symbol-file path, `(.db.splayed.append "/tmp/hits" t)`: each new
string goes into its column's own file. `(.db.splayed.append "/tmp/hits" t
"/tmp/hits/.sym")` is a `domain` error for such a table.

```lisp
(.parquet.splayed {types: [I64 SYM SYM] symfile: 'shared} "hits.parquet" "/tmp/hits")
```

When every `SYM` column chunk of the source holds its strings in a dictionary
page (the column chunk's encoding statistics say so), both conversions write
the same files at any worker count: a symbol file takes the dictionaries'
strings row group by row group in file order, as one worker reads them (the
one `.sym` of `'shared` and of `.parquet.parted` by column within a row group;
under `'column` each `.<column>.sym` its own column's, the same whenever that
column's chunks are all dictionaries), and each partition's `SYM` columns
record the symbol count one worker leaves after the partition's row groups.
Only each symbol file's index (`.sym.ix`, `.<column>.sym.ix`) and hash sidecar
(`.sym.ixh`, `.<column>.sym.ixh`) differ between two such imports: they record
the identity of the symbol file they were written for. A chunk with strings outside
its dictionary page (a writer's fallback to plain pages once a dictionary grows
large, or a column written without one) takes its strings in the order the
workers reach them, unless the import passes `reproducible: true`.

With `reproducible: true`, either conversion writes the same files at any
worker count whatever the encoding. Each such chunk is read once before the
import's tasks: its strings are interned in the same order (row group by row
group, column by column, rows in order), and each row's symbol position (4
bytes a row) is kept for the task that writes the chunk, within a sixty-fourth
of memory, so the task does not read the chunk's pages again. The order costs
time and memory where such chunks are large, and the share grows as those
columns become more of the table's work. On 8,000,000 rows of one or two such
columns holding 2,000,000 distinct strings, in tables from three to ten
columns wide, measured against an import without the option:
- about 1 to 13% more instructions, the most on the narrowest tables;
- up to about 20% more wall time on one worker, and up to about 10%
  partitioned on four workers;
- about 30 to 35% more wall time splayed on four workers;
- 75 to 300 MB more peak memory.

Imports whose `SYM` chunks are all dictionaries cost the same with or without
the option. Without the option, or with `false`, an import runs as before at the same
speed. Any other value is a `domain` error.

```lisp
(.parquet.parted {types: [I64 SYM SYM] reproducible: true} "events.parquet" "/tmp/events-db" 'events)
(.parquet.splayed {types: [I64 SYM SYM] reproducible: true} "events.parquet" "/tmp/events")
```

## `.parquet.write` { #parquet-write }

Write a table to a flat Parquet file and return the number of rows written.
The optional third argument is `{rows: n page: n}`: at most `rows` rows per
row group (default 1,048,576, any positive count) and at most `page` rows per
data page (default 65,536, 1 through 1,048,576; a page of byte arrays also
ends after about 1 MiB of values).

```lisp
(set t (table [id price name] (list [1 2 0Nl] [9.5 0Nf 3.25] ["a" "" "¢€"])))
(.parquet.write t "t.parquet")                       ;; 3
(.parquet.write t "t.parquet" {rows: 100000 page: 8192})
(.parquet.read "t.parquet")                          ;; the same table
```

Types. `I64` columns are written as `INT64`, `F64` as `DOUBLE` and `STR` as
`BYTE_ARRAY`. A `STR` column carries the `STRING` logical type (and the `UTF8`
converted type) only when every cell is valid UTF-8, as the reader's `strict`
check defines it; a column holding any other bytes is written unlabelled, so
other readers see binary, and its bytes are kept. A column with no non-null
cell is labelled. Any other column type (`SYM`, `B8`, `U8`, `I16`, `I32`,
`F32`, temporal types, `GUID`, lists) is refused with a `type` error naming the
column, before anything is written: nothing is cast. Convert such a column
first, for example `SYM` to `STR` with `(as 'STR x)`.
A partitioned table is refused at its virtual partition column; select its
rows into a table first.

Nulls. Every column is `OPTIONAL`, whether or not it holds a null, and a null
is written as a definition level with no value. What is null follows the
engine's null semantics, tested on each value: `0Nl` (`INT64_MIN`), every
`F64` NaN (and an infinity, which Rayforce reads as null) and the empty
string. So the write is lossy for those values by design: a NaN, or an empty
string, reads back as null in every Parquet reader.

File shape. One schema level (no nesting or repetition levels), codec
`UNCOMPRESSED`, `DATA_PAGE` (V1) pages only, `PLAIN` values and RLE /
bit-packed definition levels, no dictionary page. The footer holds what a
reader needs (names, types, repetition, row counts, chunk offsets, sizes,
codec and encodings) and nothing else: no statistics, page or column indexes,
Bloom filters or key-value metadata. A table of zero rows is written with its
columns and no row group.

Snapshot and failure. The table is the value passed in, read column by column
a page at a time; an encoded column is decoded once, whole, when it is
resolved, so its memory is the column's, not one page. The file is written to
a temp file of the call's own beside `path`, `<path>.<pid>.<n>.tmp`, created
only if no file of that name exists, so an existing file (a `<path>.tmp` of
yours, or another writer's temp file) is never opened, overwritten or removed,
and two writers of one `path` do not mix their bytes: the last rename wins
with one complete file. The temp file is synced, renamed over `path`, and the
directory is synced so the rename survives a crash. A refused column, an I/O
error or a failed allocation before the rename leaves an existing `path` byte
for byte and removes the call's temp file. A failed directory sync is reported
as an `io` error, although the new file is then already in place. Duplicate or
empty column names are refused. A `STR` cell longer than 4 GiB (Parquet's
`BYTE_ARRAY` length is 32 bits) is refused with a `limit` error.

The independent DuckDB and arrow-rs checks of the written files are an
opt-in script, `scripts/parquet-writer-interop.py`; it is not part of the
default build or CI.
