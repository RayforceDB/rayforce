# Storage

Columnar file I/O, splayed tables, date-partitioned storage, symbol table persistence, and CSV import/export — everything for getting data in and out of Rayforce.

## Columnar Files

Rayforce's native binary format stores a single vector per file. Each file contains the 32-byte `ray_t` header followed by raw element data. Null state is stored in the payload as type-correct sentinels; there is no separate null bitmap region. The format is designed for direct memory mapping — no deserialization needed.

The header carries a single-byte format generation. The current generation is `0`, and data written by any prior engine that produced the same layout (also generation `0`) loads unchanged — no migration required. A file whose generation the reader does not recognize is refused with a `version` error rather than mis-read; a future breaking layout change bumps the generation so old files are rejected for migration instead of silently misinterpreted.

### File Structure

```c
/*
 * Column file layout:
 *
 * Bytes  0-31:   ray_t header (type, attrs, len, etc.)
 * Bytes 32-N:    element data (len * elem_size bytes)
 *                nulls use type-correct sentinels in this payload
 *
 * String columns (RAY_STR) continue:
 * Bytes 32-N:    16-byte descriptors; a string longer than 12 bytes
 *                lives in the pool and its descriptor carries the
 *                pool offset and a 32-bit content hash
 * Bytes N+1..:   32-byte pool header, then the pool bytes
 */
```

A string column file written by the current engine stores the content hash of every pooled string in its descriptor and marks the header to say so. Loading or mapping such a file checks descriptor bounds only: no string bytes are read and no descriptor page is written, so the mapping stays shared with the page cache. Files written before the hash was stored carry padding in that field; the loaders detect the missing mark, recompute the hashes and repair them in the private mapping, without touching the file.

### C API

| Function | Description |
|---|---|
| `ray_col_save(vec, path)` | Write a vector to a column file. Handles slices, sentinel nulls, and string pools transparently. A linked column's `<path>.link` sidecar is written with it, staged first as `<path>.link.tmp` (the path plus 9 bytes). If that name cannot be created, for instance because it is past the operating system's path limit (a column path of 1015 bytes or more where `PATH_MAX` is 1024, as on macOS), the save fails with `RAY_ERR_IO` and the existing column and sidecar are left unchanged. A path longer than 1019 bytes is refused the same way. |
| `ray_col_load(path)` | Read a column file into a heap-allocated vector. The file is read entirely into memory. |
| `ray_col_mmap(path)` | Memory-map a column file. A generation-0 file is zero-copy: the returned vector points directly into the mapped file pages. Ideal for large datasets that exceed available RAM. A compressed (generation-2) file is mapped too, but the column decodes into heap memory the first time it is read. Opening a generation-2 file reads its headers and side table only: its chunk directory is read as chunks are. The extents the headers give (the file's end, its length, the side data and its entries, the index region) are held to the file's size at the open, and a chunk's directory entry when the chunk is read, as is each vector's payload against its chunk when the vector is read (whole, by range or by point): a file cut short, or with a section or a vector's payload placed outside it, fails with `corrupt`. Each vector's structure (its encoding's widths, counts, run ends and child layout, and its dictionary codes against the dictionary's bounds) is checked the first time the vector is read in an open column: a vector damaged inside its payload so that its structure cannot hold fails with `corrupt`, and a damage the structure still holds gives wrong values. Damage never crashes the process. No checksum is kept, so a damaged file is not otherwise detected (power loss, bad media); restore its root from its source or a backup, or import it again. |

Staging a sidecar does not make the two renames atomic as a pair. The save replaces the column first. If the final rename to `<path>.link` fails, the save reports an error but does not roll back the new column. It tries to remove any stale sidecar file, so the new column may load without a link.

Both `ray_col_load` and `ray_col_mmap` check `<path>.link` for I32 and I64 columns at any path length the filesystem can open. A missing or unreadable sidecar leaves the column unlinked. If there is not enough memory for the sidecar path, its contents, or the interned target name, the read fails with `RAY_ERR_OOM` instead: saving a seemingly unlinked column could otherwise erase its link.

```c
// Save a vector
ray_t* prices = ray_vec_from_raw(RAY_F64, data, 1000000);
ray_err_t err = ray_col_save(prices, "db/trades/price");

// Load into memory
ray_t* loaded = ray_col_load("db/trades/price");

// Memory-map for zero-copy access
ray_t* mapped = ray_col_mmap("db/trades/price");
// mapped->data points into file pages — no allocation
```

!!! note "Memory-mapped vectors"
    Memory-mapped generation-0 vectors have `mmod = 1` in their header, distinguishing them from heap-allocated vectors; a decoded compressed column is heap memory. The buddy allocator skips them during free. Slices of mmap'd vectors retain a reference to the parent mapping.

## Splayed Tables

A splayed table stores each column as a separate file in a directory. This is the standard on-disk representation for a Rayforce table. The schema (column names) is stored in a `.d` file alongside the data files.

### Directory Layout

```text
db/trades/
  .d                 — I64 vector of column name symbol IDs
  .sym               — symbol table (domain for SYM columns; dotfile)
  sym                — SYM column (stock tickers)
  price              — F64 column (trade prices)
  qty                — I64 column (quantities)
  time               — TIMESTAMP column
```

The symbol table is a dotfile (`.sym`, lock `.sym.lk`), so it never collides
with a user column — a table may have an ordinary column named `sym` (the
canonical ticker column), as shown above.

### Atomic table replacement

When an existing splayed table is replaced, Rayforce writes the new schema and
all columns into a fresh directory below `.generations/`. After the files are
complete, it atomically replaces the small `.current` manifest. Readers follow
that manifest, so they see either the previous complete generation or the new
complete generation — never a mixture of columns from both. A failed write
before publication leaves the previous generation selected. A cancelled write
reports `cancel` and changes nothing: the previous generation stays selected,
and a cancelled first write leaves no table behind, while files that were
already in the directory before the write are kept. Superseded generations,
and what a failed first write created, are removed afterwards; a symbolic
link found among them is unlinked, never followed, so nothing outside the
table directory is touched. Tables written by older Rayforce versions remain
readable; the first replacement upgrades the directory to the generation
layout.

Once `.current` names a generation, its files are never written again: a
save or an append writes a new generation and switches `.current`. Do not
edit, replace or add files inside a published generation (under
`.generations/`) from outside the engine, with `cp`, `rsync` or a tool that
opens a column file for update. A process that already mounted the table
does not notice such an edit until `.current` moves, and keeps reading what
it mapped (see [Loading Partitioned Data](#loading-partitioned-data) below). To change a
table, write it with `.db.splayed.set` or `.db.splayed.append`, or build a
copy and switch to it as a whole. Copy, back up and restore a root as a
whole, never a symbol file apart from its sidecars and columns (see
[Append-Only .sym Files](#append-only-sym-files)).

The table, partition and CSV entry points follow the same publication protocol.
Indexes are built in the new generation before it is published. The CSV and
Parquet converters build each column's chunk zone or string dictionary from
the rows as they are streamed and write it with the column, so a conversion
does not read its own output back. The converters add no hash index of their
own: a hash index is persisted only when the column carries one built with
`.idx.hash` when the table is saved (a table resaved from an older store keeps
a hash it already has), and a parted conversion builds none for its segments.
A table save also persists the index behind a `grouped` or `parted` attribute,
a `SYM` column's rebuilt over the symbol file's ids, and the column that index
is ordered by: by name in a compressed file, by its position in the table in
an uncompressed one, so it is restored only when the table is read whole.
An index that cannot be written (for example, the disk fills) is dropped and the
column is published without it. Writers to the same table serialize on
`.write.lock`; readers resolve the manifest once and continue using that generation. The symbol vocabulary stays at its original
location and grows append-only.

Publication keeps only the selected generation and removes the others
best-effort, so a replaced table holds one copy of itself on disk. A reader that
resolved a generation removed before it opened every file resolves the manifest
again and reads the selected one; a table already loaded stays readable. A
failed unpublished generation is removed immediately where the platform allows
it; on Windows an open mapped file can defer that cleanup until a later publish.
At the first manifest publish, the legacy root `.d` is retired so older binaries
fail loudly, and the column files it named are removed from the table
directory; nothing else there is touched.

The `.write.lock` writer lock is local-filesystem coordination. Do not rely on
it for NFS-backed shared writers.

The first write of a table directory, one without `.d` or `.current`, writes in
place. When it fails, the writer removes what it produced there and, once the
directory holds nothing else, the directory itself and every directory it
created above it, so no schema-less partition is left behind. A directory that
existed before the write is handled the same way, whether an operator pre-made
it or an earlier first write was killed: files that were there before the lock
was taken and that the write did not rewrite stay, since a directory without a
schema is not always a dead table. A partition directory left empty this way
is still a partition; `.db.parted.fill` gives it the missing tables.

`ray_splay_save` (including `.db.splayed.set`) syncs primary data and directory
entries before acknowledging publication. Inline indexes are rebuildable
accelerators written with a marker-last protocol. The bulk C API and CSV import
retain their no-fsync contract: publication is atomic for readers, but is not a
power-loss durability guarantee. An I/O error after the manifest rename (during
the final directory sync) has an uncertain commit outcome; reopen the table to
inspect the selected generation.

This protects publication of one splayed table. Coordinating a consistent
snapshot across multiple tables or date partitions still belongs to the caller.

### C API

| Function | Description |
|---|---|
| `ray_splay_save(tbl, dir, sym_path)` | Save a table as a splayed directory. Each column becomes a file named after its column symbol. Pass `sym_path` to also save the symbol table. |
| `ray_splay_load(dir, sym_path)` | Load a splayed table from a directory. Columns are memory-mapped by default. Pass `sym_path` to load the associated symbol table. |

```c
// Save table to disk
ray_err_t err = ray_splay_save(table, "db/trades", "db/.sym");

// Load table (columns are mmap'd)
ray_t* trades = ray_splay_load("db/trades", "db/.sym");
```

!!! note "Rayfall builtins"
    Use `.db.splayed.set` and `.db.splayed.get` from Rayfall to save and load splayed tables without writing C code. See the [Rayfall Storage Builtins](#rayfall-storage) section below.

## Date-Partitioned Tables

For large time-series datasets, Rayforce supports date-partitioned storage. Data is split into directories named by date, each containing a splayed table for that day's data.

### Directory Layout

```text
db/
  .sym                  — shared symbol table (domain for all partitions)
  2024.01.15/
    trades/
      sym
      price
      qty
      time
  2024.01.16/
    trades/
      sym
      price
      qty
      time
  2024.01.17/
    ...
```

The shared symbol table lives in the parted root (`db/`) as the dotfile
`.sym`; each partition is a date-named directory holding one splayed table
per table name (`db/<date>/<table>/cols`). Partitions have no own symfile and
encode their SYM columns (e.g. `sym`) against the shared `.sym`.

### Writing a Partitioned Database from Rayfall

There is no `.db.parted.set`. The supported way to write a partitioned database is to save each partition's table with `.db.splayed.set` into `<root>/<partition>/<table>`, passing the root's one shared symbol file. `.db.parted.get` then loads the result.

```lisp
(set root "/data/db")
(set symfile (format "%/.sym" root))
(.db.splayed.set (format "%/0/ohlcv" root) t0 symfile)
(.db.splayed.set (format "%/1/ohlcv" root) t1 symfile)
(.db.parted.get root 'ohlcv)              ; adds the `part` column
```

What this guarantees:

- **Directories.** `.db.splayed.set` creates the partition directory and any missing parents; nothing needs to exist beforehand.
- **Partition names.** Any name `.db.parted.get` accepts is a partition: dates (`2024.01.15`), timestamps (`YYYY.MM.DD.HH.MM.SS`) or plain integers. Integer names need not start at 0, be consecutive or be zero-padded; they are ordered by value (`1`, `2`, `10`), and the `part` column is `I64`. See [`.db.parted.get`](../namespaces/db.md#db-parted-get) for the full rule and for how mixed names are handled.
- **Shared symbol file.** Pass the same `sym_path` (conventionally `<root>/.sym`) for every partition and every table of the root. `SYM` columns of all partitions then share one vocabulary, which is what the loader reads (see [Symbol Table Persistence](#symbol-table-persistence)). New symbols append to the file, so partitions can be written one at a time, in any order.
- **Pruning.** A predicate on the key (`(== part 7)`, `(> date 2024.01.15)`) prunes from the directory names alone; it needs no `compress` option. `compress: true` matters only for pruning on a *data* column, whose per-partition minimum and maximum are kept for compressed columns and for plain columns of 65,536 rows or more.
- **Tables in every partition.** Write each table into every partition. A table that appears in later partitions only, because it was added midway, is handled by `.db.parted.fill`, which gives every partition that lacks a table an empty copy of it. It does not change existing data and a repeat call is a no-op.

### Writing a Parted Table as One Splayed Table

`.db.splayed.set` takes a parted table as it takes any other, and writes it a partition segment at a time: the table is never held in memory. Use it to merge the partitions of a root into one larger partition, or to copy a parted table elsewhere.

```lisp
(set P (.db.parted.get "/data/db" 'trades))
(.db.splayed.set "/data/merged/2024.01/trades" (xcols P (drop (cols P) 1)) "/data/merged/.sym")
```

The written table is the one an in-memory copy of `P` would be, so it keeps the partition key (`date` here) as an ordinary column unless the key is dropped first, as above. `SYM` columns are re-encoded into the destination's symbol file, and a partition without a column contributes its rows as nulls (`false` / `0` for `BOOL` and `U8`, which have no null). The writer's memory is one chunk per column, a cache of symbol positions and the indexes the save builds. None of these grows with the row count. A string column's dictionary index writes its codes to a file next to the column as they are made and keeps one copy of each distinct string in memory, so its memory grows with the number of distinct strings, not with the rows. See [`.db.splayed.set`](../namespaces/db.md#db-splayed-set) for the options and errors.

### Appending to a Splayed Table on Disk

`.db.splayed.append` adds a table's rows to the splayed table in a directory without loading it. The table on disk is mapped, and each column is written into a new generation, first its rows on disk, then the new ones, through the same writer. The new generation is then published as a save publishes one (see [Atomic table replacement](#atomic-table-replacement)). A partition can be merged into a larger table one at a time this way, and a growing table can take the rows that arrived:

```lisp
(.db.splayed.append "/data/merged/2024.01/trades" (.db.splayed.get "/data/db/2024.01.15/trades" "/data/db/.sym") "/data/merged/.sym")
```

The process's own memory does not grow with the number of rows on disk. It does grow with the number of distinct strings and symbols, because a string column's dictionary and the symbol vocabulary keep one copy of each. The time grows with the rows on disk: they are copied into the new generation, and compressed columns are encoded again. A cost proportional to the new rows alone would need a different layout, with immutable tails added to a column instead of a rewritten generation. See [`.db.splayed.append`](../namespaces/db.md#db-splayed-append) for the rules and errors.

### Loading Partitioned Data

The `ray_read_parted()` function scans all partition directories, memory-maps every column file, and assembles them into a single logical table with [parted columns](../data-types/collections.md#partitioned-columns) and a virtual `MAPCOMMON` date column.

```c
// C API: load all partitions
ray_t* trades = ray_read_parted("db", "trades");

// The result is a single table with:
// - A MAPCOMMON 'date' column derived from directory names
// - Parted columns (RAY_PARTED_BASE + base_type) for each data column
// - All segments are memory-mapped — no data copy
```

!!! note "Rayfall builtin"
    Use `.db.parted.get` from Rayfall to load partitioned tables: `(.db.parted.get "db" 'trades)`. See the [Rayfall Storage Builtins](#rayfall-storage) section below.

`xasc` and `xdesc` sort a parted table across all of its partitions, as `select` with `asc:`/`desc:` does: `(xasc trades 'price)` answers an in-memory table holding every row of every partition, the partition-key column included, in the order `(select {from: trades asc: price})` gives. The rows are copied into memory first, so the table must fit there; the stored partitions are not changed.

Mounting the same root again on the same thread reuses unchanged partitions while the earlier view is held. For a partition table behind `.current`, a cache entry records the resolved generation path and the device, inode, size, modification time and change time of the generation directory and of its `.d`: two `stat` calls a partition, whatever the number of columns. A published generation is never written again, so its column files are not looked at; one edited in place from outside the engine is not noticed until `.current` moves (see [Atomic table replacement](#atomic-table-replacement)). A root whose link to a partition is pointed at a copy is noticed, since the copy's generation directory is another one even under the same name. A table written in place by its first write, with no `.current`, still records the schema and every column file, since its next write may rewrite any of them. A partition whose `.current` moved, by a save, an append or a new column, is loaded afresh; a generation written but not yet published is not seen; a disappeared partition is dropped. Symbol columns must match the root's current domain, so a missing `.sym` is still an error. A `.sym` replaced at the same path is read afresh, and the partitions are loaded over it (see [Append-Only .sym Files](#append-only-sym-files)).

The cache holds at most 1024 partition tables per thread. GC, symbol-domain opens and the next mount discard entries whose columns have no external references; heap abandonment, heap teardown and runtime shutdown clear the thread's entries. To release a dropped view's mappings and copied LIST values immediately, call `(.sys.gc)`. C callers can also use `ray_parted_cache_clear()` from `store/part.h` to clear their thread's cache.

### Partitions without a column (ragged tables)

A partition may hold fewer columns than the first one, as long as the columns it has come first in the same order with the same names and types; a column it lacks is a NULL segment for that partition. Such a ragged table reads as the flat table with typed nulls in the missing rows, wherever its rows are read: a select over it (projections, `where:`, `asc:`/`desc:`, `take:`, `by:` and aggregates), `(at table 'col)`, the standalone `take` verb, `xasc`/`xdesc`, printing and `show`, and `ser`, whose bytes equal those of the equivalent flat table. The partition-key column's row counts give the missing rows; `BOOL` and `U8`, which have no null, read as `false` and `0`. A parted column met away from its table (through `get` on a column value rather than a query) still contributes no rows for a partition that lacks it.

A partition written with fewer columns holds no file for the ones it lacks. The first partition is the reference: each partition with fewer columns is compared with the first one's columns, not with the other partitions. If such a partition's `.d` names fewer columns than the first partition, but its directory (the generation `.current` names, or the table directory without one) still holds a regular file named after a missing column, the `.d` lost columns: `.db.parted.get` refuses the root with a `corrupt` error naming the partition and the column, rather than mounting that partition with fewer rows or with nulls in place of the data. Nothing on disk is changed. The check cannot detect a root whose partitions were all narrowed the same way (every `.d` naming the same columns while each directory still holds the rest), because no partition is left to compare with.

A missing column's file is looked up by a path built in full, within the platform's path limit. Whether rows were lost cannot be told when that path does not fit, when the partition's generation or a column name or the `.d` cannot be read, or when the file cannot be examined (a link loop, an I/O error); each of these is an `io` error. An absent name or a dangling link is not that: it is a column not written. Only partitions with fewer columns are checked, so the lock file, metadata and unrelated files never count, and a partition with every column costs nothing extra. A later partition written without columns, a partition with zero rows and the whole schema, and a written prefix of the columns still mount as before, and a first partition without columns is still refused.

!!! warning "`update` over a partitioned table materializes in memory"
    `update` on a partitioned table flattens the whole table into memory first — the parted/`MAPCOMMON` columns cannot be mutated in place — so the result is an ordinary in-memory table. It is **not** written back to the store: re-reading the root returns the original values, and the returned table loses its parted / memory-mapped identity.

### Partition Pruning

The optimizer can derive a necessary partition mask from literal comparisons or literal `in` sets on the virtual `MAPCOMMON` partition column. It applies that mask only when the remaining query shape is safe to evaluate over the retained partitions. The original `where` still runs. This is not a guarantee that every query with a date bound prunes, nor a count of physical file opens or reads.

Ordinary row-local atomic expressions retain their uncapped admission walk. Canonical nested `and`/`or`, restricted `not` conditions, grouped unary `first`/`last`, and output `count(distinct column)` can retain pruning too. So do these row-local spellings, in `where:` and in outputs: `like` with a constant pattern string, `nil?`, a symbol written `(quote x)` (always the symbol, even when a column is named `x`), and a cast of literals such as `(as 'GUID "…")` or `(as (quote GUID) "…")`, or `(as 'GUID (list "…" "…"))` as the set of an `in`; in `where:`, a `not` over such an `in` or over `nil?` too. Used as a comparison's bound (`==`, `!=`, `<`, `<=`, `>`, `>=`, on either side, under canonical `and`/`or`), a cast of one literal (not a name or a vector) to a fixed-width numeric or temporal type is the atom it denotes: `(>= ts (as 'TIMESTAMP 820972800000000000))` skips the partitions `(>= ts 2026.01.06D00:00:00.000)` skips, on the partition key and by a column's statistics, and the chunks inside the kept partitions it skips. The cast is the builtin the head holds, so an alias of `as` folds too; a head that a lexical binding shadows, or a type name that a lexical binding, a column or an output shadows, is left as written; a column or an output named `as` does not hide the builtin as the head ([#2072](https://github.com/RayforceDB/rayforce/issues/2072)). The value is the cast's own, computed once as the evaluator computes it, so the rows are the ones the comparison evaluated outside the select gives; a cast that raises is left as written and raises as before. An `in` set and a `within` range stay as written. Call heads shadowed by lexical bindings are not assumed to be the corresponding builtin; a source column of a builtin's name does not shadow it as a head, so such a query prunes as any other.

Two additional IF shapes have deliberately bounded proofs:

- **Ungrouped:** outputs under a fresh name, or under the name of a source column when no output after it mentions that name (a relabel, `k: (if (== k 'x) 'X k)`: the `if` reads the source's `k`, and only later outputs would see the relabelled one), beside any outputs the ordinary proof admits (a source column among them only as itself, `a: a`), with `from` and `where` and no other clause (an `if` output takes no `by`, `take` or sorting), and an explicit ELSE. Both branches must have one type, I64, F64, SYM or STR: columns or literals of it, or nested `if` expressions with explicit ELSE. Conditions use BOOL literals, I64, F64 or STR comparisons of one type (a null, NaN and `""` included, is the lowest value and equals itself), SYM equality/inequality, or SYM equality/inequality with a string literal, `(== s "x")`, which compares the symbol's text (a null symbol equals `""`), with canonical `and`/`or` and unary `not`. A SYM compared with a STR column, or a STR with a symbol, is a type error and keeps the full source. The proof allows 128 visits and depth 32 per IF expression. Quoted SYM names that resolve to source columns decline this proof. An `if` of this grammar may also be an operand in `where:`, as in `(== (if (== src 'x) 'A 'B) 'B)`, beside any outputs the ordinary proof admits; a comparison inside it never narrows the partition mask. The same grammar also admits an `if` as a `by:` key rather than an output, `by: {k: (if (== src 'x) 'X 'O)}` or a bare `by: (if …)`, beside keys the ordinary proof admits, with the outputs any grouped select of the ordinary proof has.
- **Grouped:** one bare I64 or SYM group key (not the partition key unless it is I64) and up to 32 outputs, each a fresh `sum(if condition then else)` with explicit ELSE and two I64 or two F64 branches, or an aggregate beside them: a native aggregate (`sum`, `count`, `avg`, `min`, `max`, `med`, `dev`, ...) or `first`/`last` of row-local arguments. Conditions must depend on a column; supported predicates include I64 or F64 comparisons and SYM equality/inequality against one unambiguous non-NULL literal. The `where` may also compare a DATE or TIMESTAMP column with a value of its own type, such as the partition key or `(>= ts 2024.01.06D00:00:00.000)` on a timestamp column. The shared proof allows 256 visits, depth 24 and 256 recorded references. No output, `where` or `by` may spell another output's name; only an aggregate beside the `sum(if)`s may spell its own (`qty: (sum qty)`). A bare projection or `count(distinct ...)` beside a `sum(if)` keeps the full source.

A `by:` key that calls a helper with an effect (one that sets a global, say) runs that helper once per kept row and keeps the full source, in either spelling, `by: (h x)` or `by: {k: (h x)}`.

These limits apply only to the added proofs, not ordinary atomic traversal. Unsupported shapes conservatively keep the original source. In particular, arbitrary calls, lexical heads, IF branches of mixed types (I64 beside F64), composite, computed or other-typed grouping, `take`/sorting in the grouped IF proof, and variadic grouped logical predicates are not covered. Nonliteral partition bounds are not resolved by this pass. Ordinary nonlocal operations such as running sums or an aggregate inside `where` can require all rows and therefore prevent pruning.

```lisp
;; A supported narrow grouped shape; the literal date bound selects partitions.
(select {from: trades where: (== date 2024.01.02) by: account
         qty_ok: (sum (if (> qty 0) qty 0)) n: (count qty)})
```

The example assumes `account` and `qty` are I64 columns. A declined proof changes optimization, not permission to substitute a different query result.

A predicate on a parted integer or temporal data column prunes as well, by the partitions' statistics: the non-null minimum and maximum of a column saved with `compress: true` (its chunk directory) or of a plain column of 65,536 rows or more (its chunk zone). A partition is dropped only when they decide the comparison false for every row, by the rule row-level zone skipping uses, so nulls are kept and a partition without statistics is kept. `(> time 2024.01.16D12:00:00.000)` over a date-partitioned table thus reads the partitions whose `time` range reaches past the literal and no other. Partition directories may also be named `YYYY.MM.DD.HH.MM.SS`, which gives a `timestamp` partition key. See [`.db.parted.get`](../namespaces/db.md#db-parted-get).

A parted table whose partition-key column was dropped, as `(xcols P (drop (cols P) 1))` does, still narrows by its data columns' statistics, as the table with its key does.

`count` written directly around a select over a parted table, `(count (select {from: P where: ...}))`, reads the same partitions as that select alone.

A date literal compared with a timestamp column or a timestamp partition key narrows as the timestamp at the start of its day does, the instant the filter compares it as: `(>= time 2024.01.16)` reads what `(>= time 2024.01.16D00:00:00.000)` reads.

A `by:` of `(xbar column bucket)` with a constant atom bucket, written or bound to a name, keeps the narrowing the `where:` gives, as a `by:` of a plain column does; so does such an `xbar` as an output.

A top-level `or` narrows to the partitions any of its operands keeps; an operand that cannot narrow keeps every partition. A `not` of a comparison narrows as the complementary comparison, a null being the lowest value: `(not (< time t))` reads what `(>= time t)` reads, and `not` over `and`/`or` follows the same rule through each operand.

`(within c [lo hi])` narrows as `(and (>= c lo) (<= c hi))` does, on the key and on a data column, when the range is a typed two-element vector, written or bound to a name. A null bound narrows nothing; the other bound still narrows. Under `not`, `within` narrows as `(or (< c lo) (> c hi))` does, and only when both bounds are usable.

A date part of the partition key compared with an integer literal narrows too: `yyyy`, `mm`, `dd`, `dow` and `doy` on a date key, and also `hh`, `minute` and `ss` on a timestamp key. Every row of a partition holds its key, so the part is the partition's, and the partitions narrow as their keys' parts compare:
- `(== (yyyy date) 2024)` reads the partitions of 2024;
- `(in (mm date) [6 7 8])` reads the summer's;
- `(>= (hh part) 9)` reads those from nine o'clock.

This holds for every comparison, `in`, `within`, and under `and`, `or` and `not`, and in `by:` and outputs as well, e.g. `by: {m: (mm date)}`. The accessor is the function the head holds, so an alias of `yyyy` narrows as `yyyy` does. A name rebound to another function, or a lexical local of that name, narrows nothing. The literal is an `I64` atom, or an `I64` vector for an `in`. Another type (`2024i`), a computed bound or a column keeps every partition, and the where still decides the rows.

## Symbol Table Persistence

The global symbol intern table maps strings to integer IDs. When saving data to disk, the symbol table must be persisted so that symbol vectors can be correctly interpreted when reloaded.

### Append-Only .sym Files

A table's symbol file, which `.db.splayed.set` and the importers write, is append-only: new symbols are appended to the end of the file without rewriting existing entries, so a symbol's position never changes and updates are incremental. One process writes a database at a time: a writer whose view of the file is out of date fails with `RAY_ERR_CORRUPT` instead of overwriting another writer's symbols (see [Running Several Instances](../guides/instances.md)).

The file is a header (the `STRL` magic and the number of symbols) followed by one record per symbol, a 4-byte length and the bytes.

The first write of a symbol file builds it under a temporary name and renames it into place. Every later `.db.splayed.set` that brings new symbols appends their records to the existing file, in place, and then writes the new count into the header; a save with no new symbols does not write the file. The header count is the commit point: the records are written first (and, in a durable save, synced to media before the count is written), so a crash leaves either the old count, or a count whose records are all there. Records past the count, left by an append that did not finish, are a torn tail: opening the file ignores them, and the next append cuts them off before it writes its own records. A file that holds fewer records than its count says is damaged and fails with a `corrupt` error.

A process that opens the file while another appends to it reads the symbols the header counted when it opened the file, never a count over records it cannot see. The records appended meanwhile are read at its next open of the file. An append cuts only bytes that no count covers: when the header no longer holds the count the process last read, its append fails with a `corrupt` error and leaves the file as it is.

A symbol file can also be replaced at the same path, for example when another process rebuilds the root and moves it into place, or removes the file and writes it again. The next `.db.parted.get` or `.db.splayed.get` of the root then reads the new file, even while this process still holds tables read from the old one. Those tables keep the old file's symbols for as long as they live, after the old file's last link is gone too. Comparing or joining a symbol column of an old table with one of a new table matches by string. A symbol added in memory to an old table (a live `insert`) stays with that table; writing it out goes through the path's current file, as for any table. Before this change, such a mount failed with `corrupt` until every old table was released. A file is replaced when the path names another file (another inode). A new file that holds, at the same positions and byte for byte, every symbol the process holds from the old one, possibly followed by more, is taken as their growth instead, as a `.csv` import into an existing table writes it: this check reads those symbols of both files once, and only when the path names another file than the one the process read or last wrote. A file that changed in place other than by an append fails with `corrupt` when the change is one a holder sees (below), and a replacement that is not a symbol file still fails with `corrupt`. On Windows, which has no file identity here, a replaced file also still fails with `corrupt`.

A symbol file changed **in place** (the same file, as `cp` over an existing file leaves it) is taken by a process that holds it only when the change looks like an append: the records it read must have the same offsets and lengths, and its first records (those on the header's page, held to a hash taken when it opened the file) the same bytes. Anything else it sees fails with `corrupt`. The file's own mapping shows the rewritten bytes once the file has been written over, so a rewrite in place that keeps those records and every length is not seen here, as damage from power loss or bad media is not. A table held while its files are overwritten in place is not supported. Its column and symbol bytes are mapped, so it may read other strings, other values or garbage until it is released. No read checks for this. To change a root that a process has mounted, write the new files elsewhere and rename them into place, as every Rayforce writer does. A held table then keeps the files it read, and the next mount reads the new ones.

Next to a symbol file of 1 MiB or more, Rayforce keeps a cache file, never synced and rebuilt when missing: `<symfile>.ix`, the index of the records' offsets and lengths, so an open reads no records.

The index is used when its entry count and the end of the records it covers are the symbol file's; which file it was written for is not compared, so a root copied or restored keeps its index. An open during which the root is moved into place reads the records of the file it opened and leaves the new root's index as it is. Its header is read when the file is opened; its blocks are read as the symbols are. A damaged index is not detected by the open. Deleting `<symfile>.ix` makes the next open read the records once and write the index anew. Earlier releases also kept `<symfile>.ixh`, block hashes for the remount check; it is no longer written or read, and removing a table's index removes one left behind.

**Copy a root whole.** A table root is copied, moved, backed up and restored as a whole. Never copy, move or replace a `.sym` apart from its `.ix` and from the column files that hold its ids: a root put together from files of different roots is not supported. Restore or import the whole root again. A deleted `.ix` is rebuilt at the next open of the symbol file, once the process has released it.

The C functions below work on the runtime's global symbol table instead. `ray_sym_save` writes the whole table to a temporary file and renames it over the target, and `ray_sym_load` merges a file into the running table.

| Function | Description |
|---|---|
| `ray_sym_save(path)` | Persist the current global symbol table to a `.sym` file |
| `ray_sym_load(path)` | Load a symbol table from disk, merging with any existing entries |
| `ray_sym_intern(str, len)` | Intern a string, returning its integer ID |
| `ray_sym_find(str, len)` | Look up a string without interning (returns -1 if absent) |
| `ray_sym_str(id)` | Resolve an ID back to its string |

```c
// Save symbol table alongside data
ray_sym_save("db/.sym");

// On startup, load symbols before loading data
ray_sym_load("db/.sym");
```

### Concurrency and Integrity

- **File locking** — `flock()` on POSIX, `LockFileEx()` on Windows. Multiple processes can safely read the symbol file; writes acquire an exclusive lock.
- **Corruption detection** — symbol files carry no checksum. The loader checks the magic, the entry count and every entry's length; a truncated or malformed file makes `ray_sym_load()` return `RAY_ERR_CORRUPT`.
- **Arena backing** — interned strings are allocated from a dedicated arena (`ray_arena_t`), making bulk allocation fast and ensuring all strings are freed together when the symbol table is destroyed.

## CSV Import and Export

Rayforce includes a high-performance CSV loader with parallel parsing, automatic type inference, and null handling. No external libraries are used — the parser operates directly on memory-mapped file contents.

### Reading CSV Files

```text
; Basic CSV load — auto-detect types, comma delimiter, header row
ray> (set data (.csv.read "trades.csv"))
sym  price   qty  date
----------------------------
AAPL 150.25  100  2024.01.15
GOOG 140.50  200  2024.01.15
MSFT 380.00   50  2024.01.15
```

### C API

| Function | Description |
|---|---|
| `ray_read_csv(path)` | Load a CSV file with default options: comma delimiter, first row as header, and automatic type inference. Empty fields are treated as null. |
| `ray_read_csv_opts(path, delim, header, col_types, n_types)` | Load with custom options: delimiter character, whether first row is a header, explicit column type array (`int8_t*`), and number of type entries. Pass `NULL, 0` for automatic type inference. |
| `ray_write_csv(table, path)` | Write a table to a CSV file with header row and comma delimiter. |

```c
// Default options
ray_t* data = ray_read_csv("trades.csv");

// Tab-delimited, no header, auto type inference
ray_t* tsv = ray_read_csv_opts("data.tsv", '\t', false, NULL, 0);

// Write results back
ray_write_csv(result, "output.csv");
```

### Type Inference

The CSV loader samples values in each column and infers types in priority order:

1. **BOOL** — `true`/`false`, `1`/`0`
2. **I64** — integer values within 64-bit range
3. **F64** — floating-point values
4. **DATE** — `YYYY-MM-DD` format (hyphen-separated)
5. **TIMESTAMP** — date + time with nanosecond precision
6. **SYM** — short repeated strings (auto-interned as symbols)
7. **STR** — fallback for everything else

### Parallel Parsing

The CSV file is memory-mapped and split into chunks. Multiple threads parse chunks in parallel, with a merge step that reconciles column types and combines partial results. For large files (100 MB+), this delivers near-linear speedup with core count.

### Null Handling

Empty fields and fields matching the null string (default: `""`) are recognized as null values. The loader writes the appropriate type-correct null sentinels into the resulting vectors and marks them with `RAY_ATTR_HAS_NULLS`.

### Symbol Merge

When loading CSV data with symbol columns, the loader interns all unique strings into the global symbol table. If a symbol table was previously loaded from disk, existing IDs are preserved and new symbols are appended.

## Cross-Platform File I/O

All file operations go through a portable abstraction layer in `src/store/fileio.{h,c}` that handles platform differences:

| Feature | POSIX | Windows |
|---|---|---|
| File locking | `flock()` | `LockFileEx()` |
| Sync to disk | `fsync()` | `FlushFileBuffers()` |
| Atomic rename | `rename()` | `MoveFileEx(MOVEFILE_REPLACE_EXISTING)` |
| Memory mapping | `mmap()` | `CreateFileMapping()` + `MapViewOfFile()` |

!!! note "Atomic writes"
    When saving column files, Rayforce writes to a temporary file first, calls `fsync()`, then atomically renames it to the target path. This prevents data corruption if the process is interrupted during a write.

## Rayfall Storage Builtins {#rayfall-storage}

Rayfall provides builtins for working with on-disk storage directly from the REPL or scripts.

### `.db.splayed.set` — Save a Splayed Table

Writes a table as column files to a directory. A symbol table file is saved automatically alongside the data.

```lisp
(set t (table [City Temp Rain]
  (list [London Paris Tokyo]
        [15 22 28]
        [120.5 60.3 200.1])))

; Save to /tmp/weather
(.db.splayed.set "/tmp/weather" t)
```

An optional third argument specifies a custom symbol table path: `(.db.splayed.set "/tmp/weather" t "/tmp/my_sym")`. Without it, a `sym` file is created in the table directory.

The table may be a parted one: it is then written a partition segment at a time, never held in memory (see [Writing a Parted Table as One Splayed Table](#writing-a-parted-table-as-one-splayed-table)).

To add rows to a table already on disk, use `.db.splayed.append` (see [Appending to a Splayed Table on Disk](#appending-to-a-splayed-table-on-disk)).

A trailing options dict selects the column file format: `(.db.splayed.set "/tmp/weather" t {compress: true})`, also after the symbol path. `true` writes generation-2 (compressed) files where eligible, `false` generation 0; when absent each file inherits (generation 2 when its source is an encoded column or the destination's current file is generation 2). Unknown keys or a non-bool value are a `domain` error. Linked and nested/list columns are always written uncompressed. Compressed files record their indexes in the file header: those you built, and the dictionary or chunk zone a save builds on its own.

A compressed float column is lossless, and a `sum` or `avg` over it gives the same bits as over its generation-0 file, at any worker count and whatever floating-point flags the library was built with. `(sum v)` and `(avg v)` of an F64 or F32 column or vector, nulls or not, and a `select` whose only aggregate is that `sum` or `avg` (no `by:`, no `where:`) add the rows in one order: row r into the r mod 32nd of thirty-two running sums inside chunks fixed by the row count, the sums combined in a fixed tree and the chunks added in order. So these forms also agree with each other. It is not the rows' left-to-right order, so the low bits can differ from a sum written as a loop. A `select` with `where:`, `by:` or other aggregates beside the sum adds row by row in its own order, again the same for both generations at a given worker count; its low bits can differ from `(sum v)`. For a `by:` over more than 65,536 rows those bits can also change with the worker count, since the groups' partial sums are combined per worker. Because each of the thirty-two running sums takes every 32nd row, data that alternates near the largest magnitudes (for example ±1.7e308) can overflow a running sum that a left-to-right loop would not, and the sum is then null.

A query that keeps a few rows of a compressed string column reads those cells where the file has them: the block of strings around each is not decoded, whether the block is a dictionary's codes or compressed text, and whether or not the filter also pruned partitions. Numbers and symbols are read the same way in most encodings. A point lookup such as `(select {from: t where: (== id 42) text: text})` therefore does not depend on a decoded copy of the column being kept in memory (`decode-cache-bytes` in [`(.sys.mem)`](../guides/memory.md)). What a column loads once, on its first read, it still loads once: a string dictionary or the table its compressed text is decoded with. A query that keeps many rows of a block decodes the block.

A `select` whose `take:` keeps the first rows, up to 65 536 of them, with no `where:`, `by:`, `asc:` or `desc:`, reads from a compressed column, single-file or parted, only the vectors those rows lie in, when those rows decoded fit in 2 MiB with a string column's texts: `(select {from: t take: 10})` decodes none of the rest and leaves no decoded copy of the whole column behind. The rows it decoded stay with the column, and a later `take:` of as many rows or fewer copies from them without decoding again. Rows past 2 MiB (about 2 000 texts of 1 KB) are read as a whole decode of the column, as any read of it is: that decode is kept under the same rules, and a later `take:` of any length copies from it. Whether the rows fit is estimated from the column's size before it is read, and the read stops at 2 MiB, the rows with their texts counted as they are kept, whatever the estimate said: rows wider than the column's mean, or a few distinct long texts a dictionary stores once and the rows repeat, are found past 2 MiB as they are read, what was read is dropped, and the take reads the whole decode, as do later takes of as many rows. They count as a kept decode does: in `decode-cache-bytes` of `(.sys.mem)` and in the table's `.mem.objsize`, dropped at a statement boundary when the kept decodes pass an eighth of the anon watermark, dropped when a whole decode of the column is kept, and freed with the column. A negative `take:` (the last rows) or a longer one reads the column whole, as before; a `where:` with a `take:` already reads only the rows it keeps.

On a compressed parted table, a grouped projection such as `(select {r: v from: t by: [g keep]})` without a `where:` decodes only the columns it reads, even when the table or its added group aliases span more than 256 columns. A dynamic lookup such as `(eval (quote v))` can still require decoding every column.

A `where:` the planner does not compile, such as an equality on a GUID column, is evaluated over the columns it names, and of a compressed parted table only those are decoded. A symbol literal in it, `'ZZ` compared with a symbol column or the `'GUID` of `(as 'GUID "…")`, adds at most the column of its name, since inside a query a quoted name of a column reads that column, and adds nothing when no column has its name. A `where:` that can reach a column by a name computed at run time (`eval`, a helper function, a table read by name) decodes every column, as before.

A save also builds indexes of its own for columns of at least 65 536 rows: a dictionary for a string column and a chunk zone (per-chunk min/max) for a numeric or temporal one. `{index: false}` builds neither, in either generation, for a table that is never queried by value (read by partition, by position or whole); the write is faster and the files are smaller. It governs only what the save builds. An index the column already carries is written as it always is: one you built (`.idx.hash`, `.idx.sort`, `.idx.bloom`), or a chunk zone a loaded column brought from its file, as when a table read from one splayed store is saved to another. A dictionary is only ever built, never carried over from the source, so `{index: false}` leaves a loaded string column without one. A column without an index reads as it does after a save of a short one. A generation-2 (compressed) save keeps a string column's dictionary only while the file with it is no larger than the generation-0 file of the same column with its dictionary, headers and padding included: 16 bytes a row plus the bytes of every string over 12 bytes for the column, 4 bytes a row and 4 bytes per distinct string for the dictionary (generation 0 reads the dictionary's strings through the column), plus 256 bytes of headers, each part padded to 32 bytes. A generation-2 dictionary also stores an uncompressed copy of every distinct string, so for mostly distinct strings (IDs, raw messages, payloads) it is left out and the column is the file `{index: false}` writes: `.idx.info` reports `index: 'none`. 140 000 distinct 264-byte strings save as 39.2 MB, as raw, instead of 78.4 MB. Each file decides for its own rows, on every save, re-save, partition, write of a parted table and `.csv.splayed` or Parquet import; generation 0 is unchanged. Such a column answers equality filters, `distinct` and group-by without the dictionary's codes, so they read the strings: on 1 000 000 distinct short IDs a point filter took 0.94 ms instead of 0.04 ms and a group-by 45 ms instead of 3.8 ms, with a 3.6 MB file instead of 27.5 MB (one measurement, 28-core Linux). `{index: true}` keeps the dictionary whatever it costs, for a column filtered or grouped by value: the 140 000 strings above then take 78.4 MB. So the option has three states: absent builds the automatic indexes under this size rule, `true` builds them all, `false` builds none; a non-bool value is a `domain` error. The CSV and Parquet converters take no `index` option and follow the size rule. `compress`, `symfile` and `index` combine in one dict: `{compress: true index: false}`.

`{durable: false}` skips every fsync of the save (column files, symbol files, directories), the path `.csv.splayed` and the Parquet import already take; `true`, the default, syncs as before. Column files are still written through temporary files and atomic renames, so a reader sees whole files; the shared symbol file is appended to in place, as described under [Append-Only .sym Files](#append-only-sym-files). A crash or power loss may lose the write or leave it torn. For a table that is republished often and can be rebuilt from its source. A non-bool value is a `domain` error; it combines with the other options: `{durable: false compress: true}`.

### Compressed floating-point environment

Generation-2 compressed F32/F64 I/O requires **default floating-point controls** on every calling/executing thread: round-to-nearest (`FE_TONEAREST`), masked FP exceptions, and gradual underflow (FTZ and DAZ disabled). Embedders must maintain those controls during calls. Rayforce does not silently change or normalize them; sticky exception status flags need not be clear and arithmetic may set them. Detected unsupported controls produce `fpenv` (`RAY_ERR_FPENV` in C), not a corruption error. Restore supported controls before retrying the same mapped column; an environment failure is transient, not permanently cached.

The refusal applies conservatively to compressed float writes and whole-column materialization, including decoded-cache hits and non-ALP encodings. ALP range decoding also checks the executing thread. It does not change the file format or require every non-ALP range read to reject nondefault controls.

Detection is deliberately limited: standard rounding is checked, plus SSE rounding, FTZ/DAZ and exception masks on supported x86 SSE builds. This is **not a complete portable FP-environment validator**: x87 trap masks are not checked, and on other native architectures only standard rounding is checked. WebAssembly has fixed nearest rounding. Maintaining other required controls remains the embedder's responsibility; passing a check is not proof that every control is supported.

### `.db.splayed.get` — Load a Splayed Table

Loads a splayed table from a directory. Columns are memory-mapped: generation-0 files for zero-copy access, while a compressed (generation-2) column decodes into heap memory the first time a query reads it.

```lisp
(.db.splayed.get "/tmp/weather")
```

```text
┌─────────┬──────┬────────────────────┐
│  City   │ Temp │        Rain        │
│   SYM   │ I64  │        F64         │
├─────────┼──────┼────────────────────┤
│ 'London │ 15   │ 120.5              │
│ 'Paris  │ 22   │ 60.3               │
│ 'Tokyo  │ 28   │ 200.1              │
└─────────┴──────┴────────────────────┘
```

An optional second argument specifies the symbol table path: `(.db.splayed.get "/tmp/weather" "/tmp/my_sym")`.

### `.db.parted.get` — Load a Partitioned Table

Loads a date-partitioned table. The first argument is the database root directory, the second is the table name as a quoted symbol.

```lisp
; Load the "trades" partitioned table from db/
(set dbroot "/tmp/rayforce-storage-db")
(set symfile (format "%/.sym" dbroot))
(set jan15 (table [sym price qty] (list [AAPL GOOG] [150.5 2800.0] [100 50])))
(set jan16 (table [sym price qty] (list [MSFT] [410.0] [75])))
(.db.splayed.set (format "%/2024.01.15/trades" dbroot) jan15 symfile)
(.db.splayed.set (format "%/2024.01.16/trades" dbroot) jan16 symfile)
(.db.parted.get dbroot 'trades)
```

This scans all date-named subdirectories under `db/` (loading `db/<date>/trades/` from each), memory-maps every column, and returns a single table with a virtual date column. Partition pruning applies to subsequent queries.

### `.db.parted.tables` — List a Root's Table Names

Returns a sorted `sym` vector of the table names available under a partitioned database root — the table subdirectories of the **most recent** (last, sorted) partition, which reflects the current table set. Each name can be passed straight to `.db.parted.get`; nothing is loaded by this call.

```lisp
; Discover which tables live under db/, then load each one
(.db.parted.tables dbroot)                ; => [`trades]
(map (fn [t] (.db.parted.get dbroot t)) (.db.parted.tables dbroot))
```

### `.db.parted.fill` — Backfill Missing Tables Across Partitions

For every table present in **any** partition, ensures **every** partition has it: a partition missing the table gets an **empty** copy whose schema is taken from the most recent partition that has it. This keeps queries that span partitions from failing on a partition where a table is absent — typically a table added partway through the database's life. Returns a sorted `sym` vector of the partition names it filled (empty when nothing needed fixing, so a repeat call is a no-op). Requires write permission on the root.

```text
; `news` was only added from 2024.01.10 onward; backfill the earlier days.
(.db.parted.fill "db")                  ; => [`2024.01.01 … `2024.01.09]
; now every partition has every table — the empty copies add no rows.
(count (.db.parted.get "db" 'news))     ; unchanged
```

### `.db.parted.append` — Append Rows to a Partition on Disk

Appends a table's rows to the partition of a given key: the last partition grows (a new generation of it, published by its `.current`), a strictly later key makes a new partition (built in a dot directory of the root and renamed into place, with an empty copy of the last partition's other tables), and an earlier key is refused before anything is written, as a parted `insert` refuses it. The root's partition-key type and its directory spelling are kept, symbols go to the root's `.sym`, and appends to one root are serialized by the root's `.parted.lock`. A table already mounted keeps its rows; mount it again to see the new ones. See [`.db.parted.append`](../namespaces/db.md#db-parted-append).

```lisp
(.db.parted.append "db" 'trades 2024.01.16 (table [sym price qty] (list ['AAPL] [151.0] [10])))
(count (.db.parted.get "db" 'trades))   ; the rows on disk, the new ones included
```

## Symbol Table Management

Symbol tables are persisted automatically when you use `.db.splayed.set`. A `.sym` file is written into the table directory containing all interned symbol strings. When loading with `.db.splayed.get` or `.db.parted.get`, the symbol table is loaded first so that symbol columns decode correctly.

At the C API level, `ray_sym_save(path)` and `ray_sym_load(path)` handle persistence directly. `ray_sym_save` writes the whole runtime table to a temporary file and renames it over `path`; one process writes a given file.

## Working Example: Round-Trip

A complete workflow: create a table, save it to disk, load it back, and verify the data.

```lisp
; 1. Create a table
(set t (table [City Temp Rain]
  (list [London Paris Tokyo]
        [15 22 28]
        [120.5 60.3 200.1])))

; 2. Save as splayed table
(.db.splayed.set "/tmp/weather" t)

; 3. Load it back
(set loaded (.db.splayed.get "/tmp/weather"))

; 4. Query the loaded table
(select {from:loaded where: (> Temp 20)})
```

```text
┌────────┬──────┬────────────────────┐
│  City  │ Temp │        Rain        │
│  SYM   │ I64  │        F64         │
├────────┼──────┼────────────────────┤
│ 'Paris │ 22   │ 60.3               │
│ 'Tokyo │ 28   │ 200.1              │
└────────┴──────┴────────────────────┘
```

The loaded table is fully functional — you can run `select`, `update`, joins, and aggregations on it just like an in-memory table. Symbol columns resolve correctly because the symbol table was saved and loaded alongside the data.

## Duration column compatibility

TIMESPAN uses the concrete type tag 16 and a signed 64-bit nanosecond
payload. Serialization, generation-0 and generation-2 splayed columns,
and partitioned columns preserve the tag and `0Nn` nulls. Tags 14 and 15
remain internal selection and encoded-column tags.

Readers built before TIMESPAN support reject the new tag, including when
it appears in a table schema. Upgrade readers before writing duration
columns to shared storage. Existing column tags and format generations
retain their meanings. Parquet logical time and duration mappings are
separate from this column format.

## GUID hash index compatibility

A splayed save persists a hash index on a GUID column (`.idx.hash`,
`grouped`) in both format generations, so the index is there after a
load. Readers built before GUID hash indexes, v3.0.1 among them, treat
the two generations differently:

- **Generation 0.** They decline the index and load the column without
  it; every answer is the same.
- **Generation 2** (`{compress: true}`). They open the table and read its
  other columns, but reading the GUID column fails with
  `corrupt: index kind 1 is not admitted on type GUID`. The values on
  disk are intact; only the index is unknown to them.

Upgrade readers before writing indexed GUID columns to shared
generation-2 storage, or save the column without its index
(`.idx.drop`). Hash indexes on other column types, including one an
append extended, keep the format older readers read. Existing column
tags and format generations retain their meanings.

## Compressed GUID columns

`{compress: true}` stores each 1024-row vector of a GUID column in one of
three encodings, which `.idx.info` reports under `enc`:

- `const`: every row holds the same value, or every row is null.
- `guid_dict`: a table of the vector's distinct GUIDs, in the order they
  first occur, and a code per row into it ([#2207](https://github.com/RayforceDB/rayforce/issues/2207)).
  The null GUID is an entry like any other value. The codes are stored
  raw, bit-packed or as runs, whichever is smallest. A vector uses this
  encoding when it is at most 7/8 of `raw` (the gain every encoding needs)
  and has at least 64 rows; a shorter vector, only ever a column's last,
  stays `raw` or `const`.
- `raw`: 16 bytes a row.

A column of ids that repeat, such as order ids on the rows of each order,
therefore shrinks with its repeats: 102 400 rows with 10 rows per id take
about a seventh of the plain column in runs of 10, and about a quarter
interleaved. Random, unique GUIDs stay `raw` and vectors of one value stay
`const`, at the same size as before.

The format of a column file says which readers can read it. A GUID column
with at least one `guid_dict` vector is written with header version 2.
Every other compressed column is written with version 1, byte for byte as
before. This build reads both versions. Readers built before `guid_dict`
read only version 1. They refuse a table with a version-2 column with
`version`, naming the column (`column 'g' failed to load: generation-2
header version 2`), instead of returning wrong GUIDs. An append encodes
the column again, so appending repeated GUIDs to a version-1 column can
make it version 2. Upgrade readers before writing such columns to shared
storage, or save the table with `{compress: false}`.

A GUID vector stored with an encoding other than these three, or with a
body shorter than its encoding needs, fails with `corrupt`, naming the
column, and returns no data. The same applies to a `guid_dict` vector in a
version-1 file.

## Float infinity compatibility

An F64 or F32 infinity now becomes the null where float data enters the
engine: in the deserializer (`de`, an IPC message, the journal, an object
file) and in the Parquet reader, including the `.parquet.splayed` and
`.parquet.parted` imports (see [Floats](../language/syntax.md#floats)).

Splayed and parted column files are not such a door: a column is read as it
is stored, mapped or copied, and nothing is converted when a table is mounted
or loaded. That holds for every column type. A LIST column is included: its
F64 and F32 cells are rebuilt by the column reader, not by the deserializer.

Builds before this change could write raw infinities into such files, for
example by importing a Parquet file that held one with `.parquet.splayed`, or
by saving with `.db.splayed.set` a vector read through `de` or
`.parquet.read`, or a `select` whose output was a constant such as
`(log 0.0)`. A column written that way, or a LIST column whose float cells
hold one, keeps its infinities when it is loaded:

- a direct call and a `select` over it both see the infinity (`(neg c)` is
  `-inf` for an `inf` cell);
- a cell taken as an atom (`(first c)`) is the infinity too, but the same atom
  read through the deserializer (`(de (ser (first c)))`) is the null, and so
  is a builtin's answer for it (`(neg (first c))` is `0Nf`).

To clean a table, re-import it from its source, or read it through a door and
write it again, for example `(.db.splayed.set dir (de (ser t)))` for a loaded
table `t`. This build writes an infinity into a column file only when it
copies one from such an old column.

