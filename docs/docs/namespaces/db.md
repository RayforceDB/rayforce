# `.db.*` — on-disk tables

Persist and reload tables. Rayforce stores tables in two on-disk shapes:

- **Splayed**: one directory per table, one file per column, plus a `.d` schema file and a `.sym` symbol-table file. The standard layout for a single-table dataset.
- **Partitioned (parted)**: a database root containing one subdirectory per partition (date or other numeric/dotted name); each partition contains splayed-style table directories. A single shared `.sym` file sits at the root. The query optimizer can prune partitions when predicates select on the virtual `MAPCOMMON` partition column.

The `get` builtins memory-map every column file — load is constant-time regardless of dataset size. `set` writes a table's columns to a splayed directory. A loaded parted table can also grow an in-memory live tail with `insert`; that operation is deliberately separate from persistence.

!!! note "Restricted under `-U`"
    `.db.splayed.set`, `.db.splayed.append`, `.db.parted.fill` and `.db.parted.append` are `RAY_FN_RESTRICTED` (they write to disk). The `get`/`tables` builtins are read-only and unrestricted.

## Reference

| Function | Arity | Flags | Description |
|---|---|---|---|
| [`.db.splayed.set`](#db-splayed-set) | variadic | restricted | Save table as splayed columns to a directory |
| [`.db.splayed.append`](#db-splayed-append) | variadic | restricted | Append a table's rows to a splayed table on disk without loading it |
| [`.db.splayed.get`](#db-splayed-get) | variadic | — | Load splayed table from a directory |
| [`.db.parted.get`](#db-parted-get) | variadic | — | Load partitioned table from root directory |
| [`.db.parted.tables`](#db-parted-tables) | variadic | — | List table names under a parted root (from the most recent partition) |
| [`.db.parted.fill`](#db-parted-fill) | variadic | restricted | Backfill missing tables across a parted db's partitions |
| [`.db.parted.append`](#db-parted-append) | variadic | restricted | Append a table's rows to one partition of a parted table on disk |

## `.db.splayed.set` { #db-splayed-set }

Signatures:

- `(.db.splayed.set "dir" tbl)` — write columns to `dir/`; emit a `.sym` file in the same directory.
- `(.db.splayed.set "dir" tbl "sym_path")` — write the symbol table to a custom location (typically a shared db-root `.sym`).
- `(.db.splayed.set "dir" tbl opts)` and `(.db.splayed.set "dir" tbl "sym_path" opts)` — the same with an options dict.

`compress` (dict option, `{compress: true}` or `{compress: false}`): `true` writes generation-2 (compressed) column files where the column is eligible; `false` writes generation 0; when absent each file inherits: generation 2 when its source is an encoded column or the destination's current file is generation 2, else generation 0. Keys other than `compress`, `symfile`, `index` and `durable`, and a non-bool `compress`, are a `domain` error, as is a second options dict. Linked and nested/list columns are always written uncompressed. A compressed file keeps its chunk zones and persists the column's hash, sort, bloom and dictionary index (`.idx.info` shows it), so a reload needs no rebuild. A string column's dictionary is left out when it would make the file larger than the generation-0 one (mostly distinct strings) unless `index` is `true`; see the `index` option below.

`symfile` (dict option, `{symfile: 'shared}` or `{symfile: 'column}`): `'shared`, the default, writes one symbol file for every `SYM` column; `'column` gives each `SYM` column its own, `.<column>.sym` next to the column file (in the generation being written), holding that column's vocabulary only. `.db.splayed.get` resolves a column over its own symbol file whenever it has one. `'column` together with an explicit `sym_path`, or for a partition of a parted table, is a `domain` error; so is any other value.

`index` (dict option, `{index: true}` or `{index: false}`): the indexes a save builds on its own for a column of at least 65,536 rows, a dictionary for a string column and a chunk zone for a numeric or temporal one. It has three states:

- absent: the save builds them, except that a generation-2 (compressed) string column is written without its dictionary when the file with it would be larger than the generation-0 file of the same column, as for mostly distinct strings (IDs, messages, payloads). That column is the file `{index: false}` writes and `.idx.info` reports `index: 'none`.
- `true`: the save builds them and keeps every string column's dictionary, whatever it adds to the file.
- `false`: the save builds none, in either generation.

An index the column already carries (one built with `.idx.hash`, `.idx.sort` or `.idx.bloom`, or a chunk zone a loaded column brought from its file) is written in all three. A string column without its dictionary answers equality filters, `distinct` and group-by by reading the strings: on 1,000,000 distinct short IDs a point filter took 0.94 ms instead of 0.04 ms and a group-by 45 ms instead of 3.8 ms, with a 3.6 MB file instead of 27.5 MB (one measurement, 28-core Linux). Save such a column with `{compress: true index: true}` when it is filtered or grouped by value; 140,000 distinct 264-byte strings then take 78.4 MB instead of 39.2 MB. A non-bool value is a `domain` error. See [Storage](../storage/index.md) for the size rule.

`durable` (dict option, `{durable: true}` or `{durable: false}`): `true`, the default, keeps the existing durable save: a column file, a symbol file or a directory that this write changes is fsynced before the write reports success (a clean symbol domain with nothing new to write is already on disk and is not rewritten). `false` takes the bulk path (the one `.csv.splayed` and the Parquet import use): none of the column files, symbol files or directories is fsynced. Column files are still written under temporary names and renamed into place, so the rename stays atomic and a reader still sees whole files. The shared symbol file is not rewritten when it already exists: new symbols are appended to it in place (see [Append-Only .sym Files](../storage/index.md#append-only-sym-files)), and only its first write goes through a temporary name and a rename. After a crash or power loss the write may be lost or torn (part new, part old, or files missing data). For an append (`.db.splayed.append`, `.db.parted.append`) the previous generation is deleted right after the `.current` switch, which was never synced, so a power loss can lose or tear the whole table, not only the rows appended. Use it for a table that is republished often and can be rebuilt from its source. It combines with `compress`, `symfile` and `index`: `{durable: false compress: true}`. A non-bool value is a `domain` error.

Compressed F32/F64 writes and whole-column materialization require default FP controls (nearest rounding, masked exceptions, no FTZ/DAZ) on every calling/executing thread. Rayforce never silently normalizes the host's controls. Detected unsupported controls return `fpenv`; restore supported controls before retrying. Detection is not a complete portable validator: see [the compressed floating-point environment contract](../storage/index.md#compressed-floating-point-environment) for conservative refusal scope, platform-specific checks, and embedder responsibilities.

**A parted table** (one loaded with [`.db.parted.get`](#db-parted-get)) is written without holding it in memory: each column is written a partition segment at a time, a segment of a plain partition straight from its mapped file and a compressed one decoded a chunk (65,536 rows) at a time, so the process's own memory does not grow with the table's rows. The result is the table its in-memory copy would be: the partition key (`date`, `part`, …) is written as an ordinary column holding each row's key, `SYM` columns are re-encoded into the destination's symbol file, and a partition that lacks a column contributes its rows as nulls (`false` / `0` for `BOOL` and `U8`, which have no null), as in the in-memory copy. Drop the key from the written table with `xcols`, e.g. `(xcols P (drop (cols P) 1))`. When `compress` is absent, a parted column follows the inherit rule above: it is written at generation 2 when any of its partitions is compressed (so a root mixing plain and compressed partitions writes the whole column at generation 2) or when the destination's current file is generation 2, else at generation 0. The dictionary index a save builds for a string column of 65,536 rows or more is built the same way: its codes go to a file next to the column as they are made, so it holds one copy of each distinct string in memory instead of 4 bytes a row: its memory follows the column's distinct strings, not its rows. Use it to merge the partitions of a root into one splayed table, or to copy a parted table elsewhere.

Returns `tbl` (retained), so the call can be threaded inside a larger expression.

Errors: `type` (dir/sym not strings, tbl not a table), `domain` (a path empty or too long, see [Path lengths](#path-lengths); a parted column built through the C API whose segments come to a different row count than the table's, which Rayfall cannot produce), `nyi` (a parted column of a type without a streamed form, such as a list column; nothing is written), `limit` (a list column nested deeper than 512 levels, or one that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output; nothing is written), and any `io`/`oom`/`corrupt` error code surfaced by the splayed writer.

```lisp
(set t (table [city temp rain]
  (list ['London 'Paris 'Tokyo] [15 22 28] [120.5 60.3 200.1])))

(.db.splayed.set "/tmp/weather" t)
```

## `.db.splayed.append` { #db-splayed-append }

Append a table's rows to the splayed table in a directory, without loading the table on disk.

- `(.db.splayed.append "dir" tbl)` — the symbol file is resolved as `.db.splayed.set` resolves it: `dir/.sym`, or the root's `.sym` for a partition of a parted root.
- `(.db.splayed.append "dir" tbl "sym_path")` — name the symbol file.
- `(.db.splayed.append "dir" tbl opts)` and `(.db.splayed.append "dir" tbl "sym_path" opts)` — the same with an options dict: `index` and `durable`, as for [`.db.splayed.set`](#db-splayed-set). Any other key is a `domain` error, `compress` and `symfile` included: an append keeps each column's generation (a compressed column stays compressed) and the table's symbol-file layout (`'shared` or `'column`). A key that is not a symbol, as in `(dict [1] [2])`, is a `domain` error too, refused before anything is written. An empty dict takes the defaults.

`tbl` must have the target's column names, in any order; its rows are written in the target's column order. Each column must have the type of the target's column of that name. Columns may be in-memory vectors or columns of a loaded (mapped) table, such as a partition read with `.db.splayed.get`.

The target is mapped, not loaded. Under the table's write lock, each column is written into a new generation, first the rows on disk (read from the mapped file, a compressed one a chunk of 65,536 rows at a time), then the new rows. Then the new generation is published as a save publishes it: the new symbols are appended to the symbol file and flushed first, then the columns are written, then `.d`, then `.current` is switched. A crash or a failure before the switch leaves the previous table current (see [Atomic table replacement](../storage/index.md#atomic-table-replacement)). The process's own memory does not grow with the number of rows on disk, but it does grow with the number of distinct values. A string column's dictionary index is rebuilt over every row. Its codes go to a file as they are made, but it keeps one copy of each distinct string in memory, and the symbol file keeps its vocabulary in memory too. One measurement on a two-core Linux host: appending one row to a table whose string column holds 100,000, 500,000 or 1,000,000 distinct strings peaked at 21, 63 and 111 MiB. Appending 1,000,000 rows over a fixed vocabulary peaked at about 15 MiB, whether 1, 4 or 8 million rows were on disk. `{index: false}` builds no dictionary. The rows on disk are copied into the new generation, so an append takes time in proportion to the table's size on disk (compressed columns are decoded and encoded again). New symbols are appended to the symbol file and the symbols already in it keep their positions. A `SYM` column is widened when the symbol file outgrows the column's width. A linked column keeps its link. An index the target column carries that the save does not build itself (one built with `.idx.hash`, `.idx.sort` or `.idx.bloom`) is not carried into the new generation. Build it again after the append if you need it.

If no table is published in `dir`, `tbl` is written there, as `.db.splayed.set` would write it. A table with no rows writes nothing and leaves the target as it was. Returns `tbl` (retained).

Use it to merge partitions one at a time into one splayed table, and to add the rows that arrived to a growing table without rewriting it from memory:

```lisp
(set root "/data/db")
(.db.splayed.append "/data/merged/trades" (.db.splayed.get (format "%/2024.01.15/trades" root) (format "%/.sym" root)))
(.db.splayed.append "/data/merged/trades" (.db.splayed.get (format "%/2024.01.16/trades" root) (format "%/.sym" root)))
```

Errors (all but the last item are raised before anything is written):

- `domain`: `tbl` does not have the target's column names, or a path is empty or too long (see [Path lengths](#path-lengths)). Also a symbol-file path given for a target whose `SYM` columns have symbol files of their own, or an unknown option or a non-bool option value.
- `type`: a column's type differs from the target's, `dir` or `sym_path` is not a string, `tbl` is not a table, or the third or fourth argument is not a string or an options dict.
- `nyi`: `tbl` is a parted table (write it with `.db.splayed.set`, or append its partitions one at a time), or the target has a list column.
- `corrupt`: the target's published directory (the generation `.current` selects, or the table directory) holds a regular column file that its `.d` does not list, as when `.d` was shortened by hand. No write leaves such a file, and appending would publish a table without that column and delete the generation that holds its data. The message names the column. The check runs under the table's write lock, before any column or symbol is written. A listed column's `<column>.link` file is part of the table and is not refused, nor is a table written with fewer columns (it has no file for them).
- `access`: the call comes from an IPC peer of a server started with `-U`.
- Also any `io`, `oom` or `corrupt` error from the writer. An error raised before `.current` is switched publishes nothing, and the previous table stays current. The switch is the commit point. With `durable` (the default), the table directory is synced after it. If that sync fails, the call answers `io` with a message saying that the rows were published, and they are: a reader sees the new table, but it may not survive a power loss. Reopen the table and check its row count before appending the same rows again.

```lisp
(.db.splayed.set "/tmp/weather" (table [city temp] (list ['London 'Paris] [15 22])))
(.db.splayed.append "/tmp/weather" (table [temp city] (list [28] ['Tokyo])))
(count (.db.splayed.get "/tmp/weather"))   ; 3
```

## `.db.splayed.get` { #db-splayed-get }

Signatures:

- `(.db.splayed.get "dir")` — look for `dir/.sym` automatically.
- `(.db.splayed.get "dir" "sym_path")` — use a custom symbol-table path (e.g. a shared db-root sym).

Returns a `table` with every column memory-mapped. Generation-0 columns are read in place — zero allocation per row; a compressed (generation-2) column decodes into heap memory the first time a query reads it.

If `.d` is not a string vector, the reader reports `corrupt`. It shortens long directory names to show the end of the path and the full reason.

If the symbol file (`sym_path`, or a column's own `.<column>.sym`) cannot be read as one, the reader reports `corrupt`, and `io` when a column's own file cannot be examined. The message shows a `sym_path` longer than 120 bytes, or a column's file path longer than 72, as `...` and the end of the path, so the reason is always whole. `.db.splayed.append` and `.db.parted.fill` report a bad `sym_path` the same way.

```lisp
(set loaded (.db.splayed.get "/tmp/weather"))
(select {from: loaded where: (> temp 20)})
```

## `.db.parted.get` { #db-parted-get }

Signature: `(.db.parted.get "db_root" 'tbl_name)`. The table name **must** be a quoted symbol atom (e.g. `'trades`), not a string.

Calling it again on the same thread reuses unchanged partitions while the earlier view is still held. For a partition behind `.current`, the loader checks the resolved generation path and the device, inode, size, modification time and change time of the generation directory and of its `.d`, not the column files: a published generation is never written again, and one edited in place from outside the engine is not noticed until `.current` moves (see [Atomic table replacement](../storage/index.md#atomic-table-replacement)). A partition written in place by its first write, with no `.current`, is checked file by file. New partitions and partitions whose `.current` moved are loaded afresh; disappeared partitions are dropped. An earlier view keeps its rows when a writer publishes a replacement generation.

A root whose `.sym` was replaced at the same path (another file there, as when a rebuild is moved into place) is read over the new file, even while tables read from the old one are held. Those tables keep the old file's symbols until they are released (see [Append-Only .sym Files](../storage/index.md#append-only-sym-files)). Such a mount used to fail with `corrupt`. A `.sym` changed in place other than by an append (whatever the lengths of the records written over it), or replaced by a file that is not a symbol file, is still `corrupt`. A table held while its root's files are overwritten in place is not supported: see [Append-Only .sym Files](../storage/index.md#append-only-sym-files).

Each thread caches at most 1024 partition tables, evicting the least recently mounted entries first. GC (including `(.sys.gc)`), symbol-domain opens and the next mount release cached tables whose columns have no remaining users. Dropping a view and running GC therefore releases its mappings and copied LIST payloads, even if the database directory was deleted. Thread heap teardown and runtime shutdown clear the cache.

Returns a single logical table assembled from the table directories at `db_root/<partition>/tbl_name/`. The result carries a virtual `MAPCOMMON` partition column derived from directory names, and every data column is a `RAY_PARTED_*` view over the segment files. Supported `select` shapes can prune partitions using literal bounds on the virtual column or on a date part of it (`(== (yyyy date) 2024)`), and on a data column whose partitions carry statistics (see below); see [Partition Pruning](../storage/index.md#partition-pruning) for admission limits and conservative declines.

The scan skips entries starting with `.` and names containing anything other than ASCII digits and dots. For example, `abc` and `.5` contribute neither keys nor rows, even if they contain the requested table. The remaining names determine the key type and order **as a set**:

- All `YYYY.MM.DD` dates give a `date` column in chronological order.
- All `YYYY.MM.DD.HH.MM.SS` timestamps give a `timestamp` `part` column in chronological order. Each must be a real calendar date and time of day, to the second, in a year whose nanoseconds fit `int64` (about 1708 to 2292).
- If every name is digit-only, `part` is `int64`, ordered by value: `1`, `2`, `10` load as `[1 2 10]`. Only in this case does a value too large for `int64` cause `corrupt`. The message names an offending directory.
- Otherwise `part` is `sym`, sorted by name. This includes mixed forms and impossible dates or times. For example, `99999999999999999999` alongside `1.5` is a literal symbol, not an integer overflow.

!!! note "Compatibility"
    `YYYY.MM.DD.HH.MM.SS` names used to load as a `sym` `part` column; they now load as `timestamp`. Mixed sets are unchanged.

```lisp
(set dbroot "/tmp/rayforce-parted-db")
(set symfile (format "%/.sym" dbroot))
(set jan15 (table ['sym 'price 'qty]
             (list ['AAPL 'GOOG] [150.5 2800.0] [100 50])))
(set jan16 (table ['sym 'price 'qty]
             (list ['MSFT] [410.0] [75])))
(.db.splayed.set (format "%/2024.01.15/trades" dbroot) jan15 symfile)
(.db.splayed.set (format "%/2024.01.16/trades" dbroot) jan16 symfile)
(set trades (.db.parted.get dbroot 'trades))

;; A supported partition predicate; physical I/O depends on the query and storage.
(select {from: trades where: (== date 2024.01.15)})
```

Errors: `domain` (arity != 2, `tbl_name` invalid, or the root empty or over 1023 bytes), `type` (root not a string or name not a sym), `name` (sym ID unknown), `corrupt` (integer overflow in an all-digit set, a [partition schema mismatch](#partitions-with-different-columns) or a [stale `.d`](#recovering-from-a-stale-d) with leftover column files), `io` (for example, the reader cannot examine the path of a missing column).

An error that names the root as `parted <root>: <reason>` (from `.db.parted.get`, `.db.parted.tables` or `.db.parted.fill`) fits the 255 bytes an error holds, and the root gives way first, so a long root cannot hide the partition, the table, the column or the reason. The exception is a `.db.parted.fill` error that quotes a failure to load a table: that failure names the table's own path, and a long one can still cut it short. The root is shown whole when it is at most 120 bytes and the whole message fits; otherwise it is shown as `...` followed by as much of its end as fits.

### Partitions with different columns

The first partition in **key order**, not write order, defines the schema and must have at least one column. At mount time the reader compares each later partition's columns by position. Names and types must match at each position. `SYM` index widths may differ: partitions written with different dictionary sizes can use different widths for the same type.

A later partition can omit a **trailing** run of columns if their files are absent from the selected generation (see [Recovering from a stale `.d`](#recovering-from-a-stale-d)). In table queries those columns read as nulls (`false` for `BOOL`, `0` for `U8`). See [Partitions without a column](../storage/index.md#partitions-without-a-column-ragged-tables).

Extra, renamed, reordered or retyped columns fail the entire mount with `corrupt`. So does dropping a middle column: the next column moves into the wrong position. For example, in a separate root:

```lisp
(set root "/tmp/rayforce-parted-ragged")
(set rsym (format "%/.sym" root))
(.db.splayed.set (format "%/2024.01.15/t" root)
                 (table [sym price qty] (list ['AAPL] [150.5] [100])) rsym)
(.db.splayed.set (format "%/2024.01.16/t" root)
                 (table [sym price] (list ['MSFT] [410.0])) rsym)
(at (.db.parted.get root 't) 'qty)   ; [100 0Nl]
(.db.splayed.set (format "%/2024.01.17/t" root)
                 (table [sym qty] (list ['IBM] [10])) rsym)
(try (.db.parted.get root 't) (fn [e] e))   ; corrupt: column 1 ('qty') does not match partition 2024.01.15
```

Column positions in diagnostics start at zero. Adding a fourth column instead of dropping `price` would report `partition 2024.01.17/t has 4 columns, expected at most 3 (from 2024.01.15)`.

### Recovering from a stale `.d`

Suppose the January 16 partition in the two-day `trades` example lists only `sym` and `price` in its `.d`. Check the directory selected by `2024.01.16/trades/.current`, or `2024.01.16/trades/` itself if there is no `.current`. Only the schema and files in that directory count.

- If `qty` is absent, the shorter prefix is valid and the January 16 row reads with a null quantity.
- If a regular file named `qty` is present but that directory's `.d` omits it, `.db.parted.get` refuses the entire mount with `corrupt`. The message includes `partition 2024.01.16/trades has 2 columns, but holds the file of column 2 ('qty') of 2024.01.15, which its .d schema does not name`. The reader leaves the files unchanged.
- If the reader cannot examine the path, for example because of a symbolic link loop, the check returns `io`. A dangling link counts as absent.

This check looks only for trailing columns known from the first partition. It cannot detect the same narrowing across all partitions. A successful mount alone cannot confirm that the schema is complete.

Do not append to the table until the root mounts again. [`.db.parted.append`](#db-parted-append) refuses such a `.d` with `corrupt` only in the last partition. It does not check earlier partitions for it, so an append there still publishes its rows to a root that does not mount.

Leave the live root intact. Do not delete the unlisted file or edit the live schema. Restore a known-good backup of the entire root to a separate directory, keeping the shared `.sym`, generation pointers, schemas and column files together. Open the restored copy in a fresh process and compare the columns, row counts and values by partition with trusted records. For the two-day `trades` example restored to `./restored-db`, expect three rows and a January 16 quantity of 75.

```lisp
(set restored (.db.parted.get "./restored-db" 'trades))
(cols restored)  ;; date sym price qty
(count restored) ;; 3
(select {from: restored where: (== date 2024.01.16)})
```

### Pruning by partition statistics

A `where:` comparison of a parted integer or temporal data column with a literal (`== != < <= > >= in`, alone or as a conjunct of a top-level `and`) prunes the partitions whose statistics decide it false for every row: a partition's non-null minimum and maximum, from the chunk directory of a column saved with `compress: true` or the chunk zone of a plain column of 65,536 rows or more. The rule is the one row-level zone skipping uses, so a null (which ranks below every value) keeps its partition for `<` and `<=`, and a partition without statistics is always kept. A name bound to a constant when the select runs compares as the constant written out: an atom held by a global, a `let` or a lambda's argument, or a typed vector as the set of an `in`; a column shadows a same-named global, and a lexical local can still shadow the column, in which case this pruning rule declines. A time-series table partitioned by day therefore answers `(> Time 2024.01.16D12:00:00.000)` from the partitions of `2024.01.16` and later, with no declaration about how `Time` relates to the key; a late row in the live tail, a renamed column and a null are all found, because the statistics describe the rows themselves.

```lisp
(set jan15 (table ['time 'sym 'price]
             (list [2024.01.15D10:00:00.000 2024.01.15D20:00:00.000] ['AAPL 'GOOG] [150.5 2800.0])))
(set jan16 (table ['time 'sym 'price]
             (list [2024.01.16D00:00:00.000 2024.01.16D12:00:00.000] ['MSFT 'AAPL] [410.0 151.0])))
(.db.splayed.set (format "%/2024.01.15/trades" dbroot) jan15 symfile {compress: true})
(.db.splayed.set (format "%/2024.01.16/trades" dbroot) jan16 symfile {compress: true})
(set trades (.db.parted.get dbroot 'trades))
;; 2024.01.15 ends at 20:00: its statistics decide the comparison false,
;; and only 2024.01.16 is read
(select {from: trades where: (> time 2024.01.16D06:00:00.000)})
;; one row: date 2024.01.16, time 2024.01.16D12:00:00.000, sym AAPL, price 151.0
```

### In-memory live-tail inserts

Use `(insert parted partition-key rows)` to build a fresh logical view containing immutable history and a growing current partition; the source value remains unchanged. Quote a bound symbol, as in `(insert 'parted partition-key rows)`, to rebind it to that fresh view. A validated zero-row batch returns the existing view without rebinding or creating a partition. The source is normally a table returned by `.db.parted.get`.

The row payload describes the physical splayed schema only: omit the virtual `date` or `part` column, and supply exactly one matching value per physical column. A list follows physical column order. A table or dictionary may reorder its payload, but must contain every physical column name exactly once. Every physical column adds the same number of rows: atoms append one row, equal-length vectors a batch; an atom beside vectors of another length, or vectors of different lengths, is a `length` error, as for a flat table. Concrete vector types must match exactly. Generic `null` is accepted for sentinel-nullable columns; it becomes the empty value for `SYM`/`STR`, while non-nullable `BOOL`/`U8` reject it.

The key may equal the table's last partition key, growing the current segment, or be strictly later, starting a new current segment. Inserts into any earlier or non-last partition are rejected; historical partitions are immutable. The loaded partition keys must already be strictly increasing in their logical type. Integer directory names are ordered by value, so `1`, `2`, `10` need no zero-padding; two spellings of one value (`1` and `01`) load as equal keys and are rejected here as `corrupt`. All historical physical segments must be present. A missing segment in the last partition can be repaired only by a non-empty same-key append; until repaired it blocks advancing the key. Missing `BOOL`/`U8` cannot be null-backfilled when the partition already has rows, but a zero-row segment needs no backfill.

A nested (`LIST`) column takes a list or dictionary row's value as one cell, whether a vector, a list, an atom or `null`, so such a row adds one row to it, as for a flat table. A table payload supplies the column as a list of cells, one per row.

For a non-empty insert, the quoted-symbol form leaves the target bound to the grown view. Existing historical mmap segments are retained, while a segment receiving live rows becomes heap-backed. Queries and values that already retained the previous table remain stable snapshots; queries that resolve the symbol after the rebind see the new rows. The first same-key insert copies the active segment off its mapped file; a later key builds a new tail.

Once the current partition is heap-backed, a same-key insert through a quoted symbol appends in place: when the binding is the only holder of the table, the batch lands in the existing segments with amortized growth, so the cost follows the rows appended, not the rows the partition already holds. The binding keeps the same table. If anything else holds the table or one of its columns — a snapshot bound to another name, a query still running over it — the insert copies the active segment instead and rebinds. The copy is a table of the binding's own, so the next insert appends in place again; the snapshot keeps its rows either way. By-value `(insert parted …)` always copies. A failed insert leaves the table with the rows it had.

!!! warning "Memory only — no implicit durability"
    Live-tail insert does **not** create or change any on-disk partition, column, `.d`, or `.sym` file. An unpersisted tail is lost when the process exits. `upsert` is not supported on parted tables. To persist rows, append them to their partition on disk with [`.db.parted.append`](#db-parted-append).

All `SYM` segments in the parted table share the FILE domain loaded from the database's `.sym`. Existing rows store stable positions in that domain. A live insert resolves existing symbols there and appends novel symbols to an in-memory extension shared by every symbol column and partition; it never rewrites historical positions. Live insert alone persists neither the new vocabulary nor its rows. Explicit `.db.splayed.set` rollover writes the enlarged `.sym` first; if a later column write fails, unused vocabulary entries can remain durable and the affected physical partition must be repaired or rewritten before reload.

A typical production cycle loads history once, batches rows into the live tail during the day, then explicitly persists the completed physical partition at rollover. Serialize rollover with ingestion so the projected snapshot is stable:

```lisp
(set dbroot "/data/market")
(set symfile (format "%/.sym" dbroot))
(set trades (.db.parted.get dbroot 'trades))

;; Named batches match physical columns by name and may reorder them.
;; `date` is virtual and therefore absent from the payload.
(insert 'trades 2024.01.16
  {qty: [200 75]
   sym: ['AAPL 'MSFT]
   price: [151.0 410.0]})

;; A positional list follows physical order: [sym price qty].
;; Every column adds the same rows: an atom adds one, so a price shared by
;; the two-row batch is written as a two-element vector.
(insert 'trades 2024.01.16
  (list ['AAPL 'GOOG] [151.25 151.25] [50 25]))

;; Disk history and the heap-backed current day query as one table.
(select {from: trades where: (== date 2024.01.16)})

;; Rollover: stop/serialize ingestion, project away the virtual column,
;; persist the complete day explicitly, and reopen mmap-backed history.
(set closed-day
  (select {from: trades
           where: (== date 2024.01.16)
           sym: sym price: price qty: qty}))
(.db.splayed.set
  (format "%/2024.01.16/trades" dbroot) closed-day symfile)
(set trades (.db.parted.get dbroot 'trades))

;; The next strictly later key starts the new live tail.
(insert 'trades 2024.01.17 (list 'AAPL 152.0 100))

;; Several later memory-only dates may coexist. After advancing to the 18th,
;; only that last key may grow; another insert into the 17th is rejected.
(insert 'trades 2024.01.18 (list 'MSFT 412.0 40))
```

A complete, repeatable version is available in
[`examples/rfl/parted_live_tail.rfl`](https://github.com/RayforceDB/rayforce/blob/master/examples/rfl/parted_live_tail.rfl). It creates a small database under `/tmp`, demonstrates both batch forms and unified queries, performs rollover/reload, creates multiple live dates, and cleans up afterward:

```bash
./rayforce examples/rfl/parted_live_tail.rfl
```

## `.db.parted.tables` { #db-parted-tables }

Signature: `(.db.parted.tables "db_root")`.

Returns a sorted `sym` vector of the table names available under a parted `db_root` — the splayed-table subdirectories (those with a `.d` schema) of the **most recent** (last, sorted) partition, which reflects the current table set. Each name can be passed straight to `.db.parted.get`; nothing is loaded or bound by this call.

```lisp
(.db.parted.tables dbroot)
;; => [`trades]

;; load each discovered table by name
(map (fn [t] (.db.parted.get dbroot t)) (.db.parted.tables dbroot))
```

An existing root with no partition directories (a freshly-created or non-parted directory) lists **no tables** — the call returns an empty `sym` vector rather than failing.

Errors: `domain` (arity != 1, or the root empty or over 1023 bytes), `type` (root not a string), `io` (root missing or unreadable — `opendir` fails).

## `.db.parted.fill` { #db-parted-fill }

Signature: `(.db.parted.fill "db_root")`.

For every table that appears in **any** partition, ensures **every** partition has it: a partition missing the table gets an **empty** copy whose schema is taken from the most recent partition that does have it. This keeps `select`s that span partitions from failing on a partition where a table is absent — the typical case being a table added partway through the database's life, or a partition written before that table existed.

Returns a sorted `sym` vector of the partition names that were filled (an **empty** vector when nothing needed fixing, so a repeat call is a no-op). Requires write permission on the db root.

```text
;; trades exists in every day, but `news` was only added from 2024.01.10 on.
(.db.parted.fill "/data/db")
;; => [`2024.01.01 `2024.01.02 … `2024.01.09]   ; days that gained an empty `news`

;; now every partition has every table; cross-partition queries are safe.
(select {from: (.db.parted.get "/data/db" 'news)})
```

The filled copies are empty, so aggregate results across the db are unchanged — only the on-disk uniformity is. An existing root with no partition directories is a no-op: the call returns an empty `sym` vector. Errors: `domain` (arity != 1, or the root empty or over 1023 bytes), `type` (root not a string), `io` (root missing or unreadable), plus any `oom`/`corrupt` surfaced while reading a template or writing a copy.

## `.db.parted.append` { #db-parted-append }

Append rows to one partition of a parted table on disk.

- `(.db.parted.append "db_root" 'tbl key rows)`
- `(.db.parted.append "db_root" 'tbl key rows opts)` — `opts` takes `index` and `durable`, as for [`.db.splayed.append`](#db-splayed-append). Any other key is a `domain` error.

`rows` is a table of the parted table's physical columns, in any order, each of the type it has on disk; the virtual `date` or `part` column is left out, as for a parted [`insert`](#in-memory-live-tail-inserts). Symbols are written to the root's `.sym`, which every partition shares. Returns `rows`.

`key` is an atom of the root's key type: a `date` for `YYYY.MM.DD` partitions, a `timestamp` for `YYYY.MM.DD.HH.MM.SS` ones, an `i64` for digit-only ones and a `sym` for the others (see [`.db.parted.get`](#db-parted-get)). It goes where `insert` would take it:

- the **last** partition's key: the rows are added to that partition, as `.db.splayed.append` adds them (a new generation of its columns, published by its `.current`). The directory keeps its name: in a root of `1`, `02`, the key `2` grows `02`.
- a **later** key: a new partition. It is written in a directory of the root whose name starts with a dot, which no reader lists, with the rows and an empty copy of every other table of the last partition (so those tables still mount), then renamed to the key's name, `2024.01.16`, `2024.01.15.09.30.00`, `17` or the symbol's text, without replacing anything. An entry of the last partition that cannot be told apart from a table (a manifest that cannot be read or is broken, a schema that cannot be read, or a listing that fails part way) refuses the append before anything is published, with `corrupt` or `io`; an entry that is not a directory, or a directory with neither a manifest nor a schema, is not a table and gets no copy. The table appended to is looked at the same way in every partition: a directory of that name whose manifest or schema cannot be read is that error (`corrupt` or `io`, "cannot read table"), not a table missing from the partition, and is refused before anything is written; only a partition with no such entry, or one with neither a manifest nor a schema, lacks the table.
- an **earlier** key is a `domain` error: earlier partitions are history, as for `insert`.

A root with no partitions takes any valid key whose directory name reads back as the same key of the same type; a batch with rows creates it if missing. A table the root does not hold yet is added: its rows go to the key's partition, and every earlier partition gets an empty copy of it, so the table mounts across the root. A table that some partitions hold and others do not is refused (`corrupt`): [`.db.parted.fill`](#db-parted-fill) gives it to those that lack it.

The table's columns are those of its **first** partition, as [`.db.parted.get`](#db-parted-get) mounts them: every other partition has the same columns in the same order, or only a leading run of them (the columns it lacks at the end mount as nulls). Before anything is written the append reads the schema (`.d`) of the table in every earlier partition, in the generation its `.current` selects, and the columns of the last one, and refuses with `corrupt` a partition that has more columns than the first or names a column otherwise than the first does at that place (a renamed or reordered column): the root would no longer mount, and the append would add rows to it. Rows, the root's listing and every `.current` stay as they were, for the last partition's key and for a later one. A partition lacking trailing columns is appended to as it is: the rows have the columns of the last partition. The last partition's published directory is also checked for a column file its `.d` does not list (a `.d` shortened by hand), for the last key and a later one: that is `corrupt`, naming the partition and the column, and nothing is written, `.sym` included (see [`.db.splayed.append`](#db-splayed-append)). The append reads no column of an earlier partition, so it does not compare their types: a column whose type an earlier partition changed is not refused by the append, and `.db.parted.get` reports it (`corrupt`). Likewise, the append does not look for column files in an earlier partition. If an earlier partition's `.d` lost trailing columns whose files are still there, the append is not refused, and `.db.parted.get` refuses the root (`corrupt`, see [Recovering from a stale `.d`](#recovering-from-a-stale-d)).

The append measures the paths it can name before it writes rows, a staging directory or an empty copy. Each path holds at most 1023 bytes (see [Path lengths](#path-lengths)) and a table name at most 255; one that does not fit is a `domain` error. The root argument itself is limited as written: more than 1023 bytes, trailing slashes included, is `domain` before anything else is checked. The paths below are measured from the root without its trailing slashes, so `"/data/db/"` reaches the same limits as `"/data/db"`.

**Order of checks.** A batch with no rows takes no lock, creates no root and writes nothing. It follows the checks through step 3, not the full set of checks for a write.

1. Before making or locking the root, append checks the table directory under the key's formatted name, the root's `.sym` path and the table's final path with the files a reader opens. It checks the batch's own columns. For a missing root, a batch with rows also checks column file names against the nearest existing ancestor's name limit before creating directories.
2. A batch with rows takes the root lock (see **Writers**). Append lists the partitions if the root exists and checks the key against them. For a later key (including the first key), it then measures `<root>/.parted-append-<pid>-<n>/p/<table>` with the files a save writes, **before looking up the table in any partition**. This first check uses the current sequence number without reserving it. It covers only the incoming table and runs even for an empty batch.
3. Append checks the table directory's length in every existing partition, then looks up the table in each. If present throughout, it checks the listed spelling in the last partition and reads the table there to check the batch's columns and types. **An empty batch stops here.** It does not collect the other tables for copying or check their paths. A write can still fail with `corrupt` or `io` reading them, or `domain` for a path too long.
4. Growing an existing table in the last partition checks column file names and goes straight to the splayed generation writer, without a staging directory. Otherwise, if creating a partition, append collects the other tables of the last partition, if any, and reads them to size their empty copies. For every append that needs staging, it checks the final reader paths for the rows (using the partition's actual spelling, such as `02`), the other tables in a new partition and any empty copies of a new table in earlier partitions. It then checks column file names for these saves.
5. For each attempt to create `<root>/.parted-append-<pid>-<n>`, append takes a sequence number and checks the staged paths with that number **before creating the directory**. Another append or a retry after a name collision can give `<n>` more digits than in step 2. A new partition uses `/p/<table>` for the rows and `/p/<other>` for each copied table. A new table in the existing last partition uses `/t/<table>`. In either case a table new to the root also uses `/e<i>/<table>` for each earlier partition at zero-based index `i`. Checking the largest such index covers all these staged paths.

For each staged table, let `N` be the largest suffix allowance in bytes for a fresh save (see [Path lengths](#path-lengths)). Count `/.write.lock` (12), `/.d.tmp` (7) and each column's allowance. For an `L`-byte column name, an ordinary unlinked column needs `L + 5` for `/<column>.tmp`. A linked integer column needs `L + 11` for `/<column>.link.tmp`, including one spare byte beyond the path and its terminating NUL. For an empty copy, use the columns of the table it copies.

The condition is exact. On Linux, let `S` be the length of the staging directory's path: the root, then `/.parted-append-`, the process id in decimal, `-`, and the sequence number `n` the call takes, also in decimal. The staged table's directory is `S` + `/p` (or `/t`, or `/e<k>` for an empty copy) + `/` + the table name, and the append is `domain` before anything is staged when that directory's length plus `N` is more than 1023 bytes. At 1023 bytes exactly the check passes: 1023 is an exact fit and 1024 overflows. Passing it does not promise the write succeeds; the save can still fail later, as described below. Because `S` depends on the root, the process id and `n`, no fixed root length is the limit. For example, with a 5-digit process id and a 1-digit `n`, `S` is the root's length plus 23. For a 255-byte table name, with only ordinary unlinked columns whose names are at most 7 bytes (so `N` is 12), a table under `/p` or `/t` fits this path check with a 730-byte root (the staged table is 730 + 23 + 2 + 1 + 255 = 1011 bytes, and 1011 + 12 = 1023), while a 731-byte root gives 1024 and is `domain`, before anything is staged. The empty copy under `/e0` costs one more byte (`/e0` is three bytes, `/p` two), so the same table passes the check with a 729-byte root and not with a 730-byte one. Under other digit counts or longer column names, the same sum decides. This is the limit the append's staged path check uses; it is not a `range` error from the save in the staging directory.

A table is written under the staging directory and renamed to `<root>/<partition>/<table>`, and with a long key that final path is the longer one. For the final directory, take the largest reader allowance: `/.current` (9 bytes, looked up first), `/.d` (3), `L + 1` for `/<column>` or `L + 7` for a linked integer column's `/<column>.link`, again including one spare byte. With a valid 255-byte symbol key, table `t` and an ordinary unlinked column `v`, the final path `<root>/<key>/t` is the root's length plus 258: a 756-byte root gives 1014 + 9 = 1023, which is written and mounts, and a 757-byte root gives 1024, which is `domain` before anything is written. Before this check such a table was published and could not be read (`range`). At that exact fit, a second append with rows to the same table and partition fails with `range`: the splayed writer checks `<table>/.write.lock` first, and 1014 + 12 = 1026 bytes. It never reaches generation creation, and the table stays as it was.

If a column write fails before publication, the writer tries to remove the unpublished generation and any empty `.generations` directory it created. It keeps a preexisting directory. Cleanup is best effort if the filesystem also fails during removal.

The append also answers `domain` when the system refuses a path for its length (`ENAMETOOLONG`) while it looks a table up: the table's directory in each partition, its `.current` and its `.d` schema, and the same for each table of the last partition that a new partition copies. macOS counts the target of a symbolic link in the path (`/tmp` and `/var` are `/private/tmp` and `/private/var`) against its 1024-byte limit, so there a root near the limit can take a few bytes less than on Linux. These lookups come before any rows, staging directory or empty copy are written. For a batch with rows they come after the root and its `.parted.lock` are made (see **Writers**). A path that the system refuses for its length later, while a column file, a generation or a staged copy is written, is not turned into `domain`: the call fails with the error that the write returns, usually `io`, and cleans up as **Publication** describes.

A table is named as its directory is listed. Where the filesystem does not tell two spellings apart (macOS and Windows by default, a case-insensitive Linux directory), appending to `'Trades` in a root whose last partition lists `trades` is a `domain` error before anything is written, rather than rows added to, or overwritten by an empty copy of, `trades`; append under the listed spelling. On Windows, which drops a trailing dot or space from a name, a table name ending in one, or a symbol key ending in a dot (`'5.` would be made as `5`, an integer key), is a `domain` error. Where the filesystem tells the spellings apart (Linux by default), `'Trades` and `'trades` are two tables.

```lisp
(set dbroot "/tmp/rayforce-parted-append")
(.db.parted.append dbroot 'trades 2024.01.15 (table [sym price qty] (list ['AAPL 'GOOG] [150.5 2800.0] [100 50])))
(set trades (.db.parted.get dbroot 'trades))
(.db.parted.append dbroot 'trades 2024.01.15 (table [qty sym price] (list [75] ['MSFT] [410.0])))
(.db.parted.append dbroot 'trades 2024.01.16 (table [sym price qty] (list ['AAPL] [151.0] [10])))
(count trades)                               ; 2: the table mounted before keeps its rows
(count (.db.parted.get dbroot 'trades))      ; 4
(.db.parted.append dbroot 'trades 2024.01.14 (table [sym price qty] (list ['IBM] [190.0] [5])))   ; domain error
```

**A table already mounted does not see the rows.** A view returned by `.db.parted.get` is a snapshot: it keeps the partitions and the generation it mapped, and an append neither changes it nor rebinds it. Call `.db.parted.get` again to see the rows. It reuses the partitions that did not change (see [`.db.parted.get`](#db-parted-get)), so only the grown or new partition is mapped again. A process that keeps rows in a live tail with `insert` and persists them with `.db.parted.append` does both itself, in the order it chooses: the append does not add the rows to the tail, nor the tail to the disk.

**Writers.** Each `.db.parted.append` with rows holds the root's lock, `.parted.lock` in the root, from its first look at the partitions to the publication, so two writers using append on one root, from one process or several, run one after the other, and each checks its key against the partitions the other left. Writes that do not go through it (`.db.splayed.set` or `.db.splayed.append` on a partition, a copy into the root) are not serialized with it. A failed first append may remove the root it made, lock file included, but only when the root holds nothing else (see **Publication**); a writer waiting on that lock then takes the lock again on the root as it is now. It keeps doing so while the lock file keeps being replaced, for up to 60 seconds, and then fails with `io` saying so. A root that is kept, with its lock file, is locked by the next append like any other root. Any other failure to take the lock is an `io` error at once.

**Publication.** For a table new to the root, append stages and renames the empty copies in earlier partitions one at a time before writing the rows. Within a staged partition it writes the rows first, then reads the other tables again to write their empty copies before renaming the partition.

No rows, staging directory or empty copy are written before the checks above pass: the key, its directory name, the columns and their types, and the path lengths. By then a batch with rows has taken the root's lock, which makes the root and `.parted.lock` if they are missing. A failed check leaves them as described below. Errors from the writes themselves (a column file, a rename, a sync) come after writing has begun. The commit point is the `.current` switch of the grown partition, or the rename that puts the new partition, or the new table, under its name. An error the call returns before the commit point publishes no rows, but the root is not promised to be exactly as it was. The call removes its staging directory and the empty copies of a new table. A root that a first append made is removed on a best-effort basis only. The check runs under the root's lock, so another writer's commit is never removed:

- the root, its `.parted.lock` and the `.sym` this call wrote are removed only when a scan of the root finds nothing else in it. A failed first append of a table with no `SYM` column usually leaves no root.
- writing symbols to `.sym` also creates its lock file, `.sym.lk`, which is not removed. The scan counts it as another entry, so a first append that wrote symbols and then failed keeps the root, with `.parted.lock`, `.sym` and `.sym.lk` in it and no partition.
- a scan that fails keeps the root and everything in it. Removals that fail are ignored: the call still returns its first error. Directories above the root that the call made are never removed.

The next append takes a kept root as it is. To remove a kept root by hand, first make sure that no append to it is running. In a root that already existed, a failed append may leave new symbols in `.sym`, which only grows, as after a failed save.

After the commit point, with `durable` (the default), the directory that gained the name is synced, and so are the new directories above the root that this call made. If that fails, the call answers `io` with a message that says the rows were published, and they were: a reader sees them, but they may not survive a power loss. Mount the table and check its rows before appending them again.

**A crash, and readers during an append.** **Publication** above is about errors the call itself meets and returns. A process killed, or a machine that loses power, part way through an append runs no cleanup, and leaves:

- for a first append, the root it made and any directories it made above the root. The root keeps its `.parted.lock` and, if the append got as far as writing symbols, `.sym` and `.sym.lk`, and possibly a `.sym.tmp` from a symbol write cut short. The next append takes the root as it is; to remove it instead, first make sure that no append to it is running.
- its staging directory, `<root>/.parted-append-<pid>-<n>`. Readers and later appends never list it, and no append removes one it did not make. Once no append to the root is running (the process `<pid>` is gone), remove it by hand: nothing in it was published.
- for a table new to the root, the empty copies placed so far. They go into the earlier partitions one at a time, oldest first, before the rows are published, so a crash between two of them leaves the table in some partitions only. `.db.parted.get` of that table then fails, and the next `.db.parted.append` to it is refused with `corrupt`, until [`.db.parted.fill`](#db-parted-fill) gives it to the partitions that lack it (empty, so no rows are invented); then append the rows again. The root's other tables are not touched.
- for rows added to the last partition or put in a new one: either the rows are published (the `.current` switch or the rename happened) or they are not; a reader never sees part of them. When the crash comes after the commit point but before the sync, a power loss may still lose published rows. With `durable: false` it can lose more: rows added to the last partition are published in a new generation, and the previous one is deleted right after a `.current` switch that was never synced, so a power loss can lose or tear the whole table in that partition, not only the rows appended. Earlier partitions are never rewritten. Keep the source of the last partition until it has been appended with `durable` (the default), or rebuild that partition from its source.

Readers take no lock. A reader that mounts a table the root did not hold while an append is placing its empty copies can find it in some partitions and not in others, and fails as it would after a crash there; mount it again once the append has returned. A reader of any other table, or of a table the root already held, sees the root before or after the append, never in between.

A new partition is written as `.db.splayed.set` writes a table without options, uncompressed: a root whose partitions are compressed gets a plain one. Rows appended to an existing partition keep each column's generation, as `.db.splayed.append` keeps it.

Errors (all but the last item are raised before anything is written):

- `domain`: an earlier key; a key with no directory name (a negative integer, a date or timestamp outside the years 0000 to 9999, a timestamp with a fraction of a second, a symbol that is empty, starts with a dot or holds anything but digits and dots); `rows` lacks a column of the table, has another, names one twice or has the root's virtual key column (`date` when the key is a date, `part` for any other key type, the first append to a root included: there the other name is an ordinary column); a table name that is empty or not a plain name; a table the last partition lists under another spelling; on Windows, a table name ending in a dot or space, or a symbol key ending in a dot; an unknown option or a non-bool option value; a wrong number of arguments.
- `type`: `key` is not of the root's key type, or its name would be read back as another type (`'5` in a fresh root is an `i64` key, not a `sym`); a column of `rows` has another type than on disk; `db_root` is not a string, the table name not a symbol, `rows` not a table or `opts` not a dict.
- `nyi`: `rows` is a parted table (append its partitions one at a time).
- `corrupt`: some partitions hold the table and others do not, a partition's columns do not fit the first partition's (more of them, or one renamed or moved), or the last two partitions spell one key (`1` and `01`). `corrupt` or `io` also when a partition's directory of the table cannot be read (a broken or unreadable manifest or schema): that table is not taken for missing.
- `access`: the call comes from an IPC peer of a server started with `-U`.
- Also any `io`, `oom`, `limit` or `corrupt` error from the writer. Before the commit point nothing is published. An `io` error after it says that the rows were published.

## Path lengths { #path-lengths }

A path argument of `.db.splayed.set`, `.db.splayed.append`, `.db.splayed.get`, `.db.parted.get`, `.db.parted.tables`, `.db.parted.fill` and `.db.parted.append` holds at most 1023 bytes. An empty or longer one is a `domain` error, as for `.fs.size` and `.fs.list`: `.db.splayed.get path is empty or too long, got 1100 bytes`. A value that is not a string is a `type` error.

A save builds longer paths under its directory, and each of them must fit in 1023 bytes too. So the longest directory a save takes is 1023 bytes less the longest name it writes there. For a column of an `L`-byte name, that name is:

- `/<column>.tmp` (`L` + 5), compressed (generation-2) or not;
- `/<column>.link.tmp` (`L` + 11, including one spare byte) for a linked integer column;
- `/.<column>.sym.tmp` (`L` + 10) for a `SYM` column with its own symbol file (`{symfile: 'column}`);
- `/.stream-<column>.pool` (`L` + 14) for a column written a segment at a time: every column of a parted table, and every column of an append to a table already there; `/.stream-<column>.col.g2` (`L` + 16) when that column is compressed.

The longest also counts `/.write.lock` (12) and `/.d.tmp` (7). A save over a table already there, and an append to one, writes into a new generation, `dir/.generations/g-<time>-<pid>-<n>`. There the longest name, or `/.current.tmp` (13) if longer, comes after the generation's own name, about 35 bytes more. With a 20-byte column name, a first save takes a directory of up to 998 bytes, and a save over that table up to about 963.

A save over the limit is a `domain` error with the same message and the longest directory that fits for that table, `.db.splayed.set path is empty or too long, got 999 bytes (at most 998 for this table)`. Trailing slashes on the directory are not counted: `"/data/t/"` saves wherever `"/data/t"` does, and the longest that fits is given without them (`... got 1013 bytes (at most 1011 for this table, without the trailing /)`). It is raised before anything is written: a first save leaves no directory, and a table already there stays as it was. These limits are the ones the writer always had; before, a save over them failed with `range` or `io` partway through. One case did not fail: a linked column whose `.link.tmp` did not fit was saved without its link. It is refused now.

On macOS the kernel also refuses a path that is too long once the symbolic links in it are expanded. `/tmp` there is a link to `/private/tmp`, so a path under `/tmp` is 8 bytes longer to the kernel. A save measures an absolute directory and symbol-file path that way: the part of it that exists, with its links expanded, and the rest as written. The longest that fits is still given as the path you wrote: a 1,011-byte directory under `/tmp` gives `... got 1011 bytes (at most 1003 for this table)` there. On Linux, a path is measured as written.

A symbol-file path (`sym_path`) holds at most 1019 bytes in a save, as the writer adds `.tmp` and `.lk` to it, and 1023 bytes in a load. A longer one is a `domain` error (`.db.splayed.set symfile path is empty or too long, got 1100 bytes`) only when the table has `SYM` columns that use it. A table without them saves and loads as before. The empty `sym_path` is unchanged, and `.db.splayed.append` refuses an empty or over-long one whatever the table.

`.db.parted.append` builds a new partition, or a table new to the root, under `db_root/.parted-append-<pid>-<n>/` (about 30 bytes, and 2 more for the `p/` or `t/` below it) before it renames it into place, so a table directory there is held to the limits above with that prefix in place of `<partition>/`.

The filesystem can also limit each filename independently of the full path. When POSIX reports a byte limit, `.db.parted.append` checks the column filenames before staging a table or starting a generation. Exceeding it raises `domain`. With a 255-byte limit, a fresh plain column can use 251 bytes (`<column>.tmp`). Growing the same partition allows 243 bytes for `.stream-<column>.col`, or 240 for a compressed column's `.stream-<column>.col.g2`. String pools, dictionary codes and link files can require more space. Count UTF-8 bytes, including every byte of a multibyte character. On Windows or where the byte limit is unavailable, the filesystem can still reject the write with `io`.

## See also

- [`.csv.splayed`](csv.md#csv-splayed) / [`.csv.parted`](csv.md#csv-parted) — stream CSV directly into splayed / parted layouts.
- [Columnar Storage](../storage/index.md) — file format, mmap semantics, symbol-table persistence.
