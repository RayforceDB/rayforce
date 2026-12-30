# Collections

Vectors, lists, tables, dictionaries, and selection bitmaps — the compound data structures that organize scalar values into queryable datasets.

## Vectors

Vectors are the fundamental columnar data structure in Rayforce. A vector is a typed, contiguous array of scalar elements — every element shares the same type. Vectors are the columns inside tables and the operands in every DAG operation.

```lisp
; I64 vector (integer literals)
ray> [1 2 3 4 5]
[1 2 3 4 5]

; F64 vector (float literals)
ray> [1.0 2.5 3.14]
[1.0 2.5 3.14]

; SYM vector (unquoted identifiers)
ray> [AAPL GOOG MSFT]
[AAPL GOOG MSFT]

; BOOL vector
ray> [true false true]
[true false true]
```

### Morsel Iteration

All vector processing in Rayforce happens in **morsels** — fixed-size chunks of 1024 elements. The executor never processes an entire column at once. Instead, it iterates morsel by morsel, which keeps data in L1/L2 cache and enables pipeline parallelism.

```c
// C API: morsel iteration
ray_morsel_t m;
ray_morsel_init(&m, vec);

while (ray_morsel_next(&m)) {
    // m.base   — pointer to element data for this morsel
    // m.count  — number of elements (up to 1024)
    // m.selection — RAY_SEL bitmap (NULL = all pass)
    process_morsel(&m);
}
```

!!! note "Why 1024?"
    A morsel of 1024 int64 elements is 8 KB — fits comfortably in L1 cache on modern CPUs. This size was chosen to balance cache utilization against morsel scheduling overhead.

### Null Handling

Null state is encoded in-band via a type-correct sentinel in the payload:
`INT64_MIN` for `i64`, `NaN` for `f64`, `INT32_MIN` for `i32`/`date`/`time`,
and so on. `RAY_ATTR_HAS_NULLS` is a fast "may contain nulls" hint; when it is
clear, null-aware code paths are skipped entirely.

A cast keeps the hint truthful: an `as` to I16, I32, DATE or TIME whose result is the target's minimum (`INT16_MIN` or `INT32_MIN`, including an integer that wraps onto it when narrowed) gives the null and sets `RAY_ATTR_HAS_NULLS`, so vector and indexed reads agree. See [Null Semantics in Casting](../guides/types.md#null-semantics).

```c
// C API: null state
ray_vec_set_null(vec, 3, true);   // mark index 3 as null
ray_vec_is_null(vec, 3);           // returns true
ray_vec_is_null(vec, 0);           // returns false
```

### COW Semantics

Vectors use copy-on-write (COW) reference counting. Multiple consumers can share the same vector via `ray_retain()`. Mutation goes through `ray_cow()`, which returns the same pointer if the reference count is 1, or a fresh copy if shared.

```c
// C API: COW pattern
ray_retain(vec);           // rc: 1 → 2 (shared)

ray_t* writable = ray_cow(vec);
if (writable != vec) {
    // Got a fresh copy — vec is still shared
    // Must release writable on error paths
}
// Safe to mutate writable
```

### Vector Operations

| C Function | Description |
|---|---|
| `ray_vec_new(type, cap)` | Allocate an empty vector with capacity |
| `ray_vec_append(vec, elem)` | Append one element (may reallocate) |
| `ray_vec_set(vec, idx, elem)` | Set element at index |
| `ray_vec_get(vec, idx)` | Get pointer to element at index |
| `ray_vec_slice(vec, off, len)` | Zero-copy slice (shares data) |
| `ray_vec_concat(a, b)` | Concatenate two vectors |
| `ray_vec_from_raw(type, data, n)` | Create from existing data array |
| `ray_str_vec_append(vec, s, len)` | Append a string to RAY_STR vector |
| `ray_str_vec_get(vec, idx, &len)` | Get string at index |

## Lists

Lists are boxed, heterogeneous containers. Each element is a `ray_t*` pointer to any Rayforce object. Lists are the backbone of table column storage: a table's columns are held in a list.

```lisp
; Create a list of mixed vectors
ray> (list [1 2 3] [A B C])
; => ([1 2 3] [A B C])

; Lists can hold any type
ray> (list 42 "hello" [1 2])
; => (42 "hello" [1 2])
```

```c
// C API: list operations
ray_t* lst = ray_list_new(4);          // initial capacity 4
lst = ray_list_append(lst, vec1);      // append element
lst = ray_list_append(lst, vec2);
ray_t* item = ray_list_get(lst, 0);    // get by index
lst = ray_list_set(lst, 0, new_item);  // replace at index
```

Lists have `type = RAY_LIST` (0) and store pointers in their `data[]` array. The `len` field tracks the number of elements.

### Deeply nested lists

A list can hold a list, a dict can hold a dict, a table can hold a table in a list cell, and code can nest any of them arbitrarily deep at run time, e.g. `(times n (set L (list L)))`. Every operation stays safe on such a value: none of them crashes the process, however deep the value is or whatever mix of lists, dicts and tables it is nested through.

- **Exact at any depth:** comparing and hashing nested values as keys, through lists, dicts and tables alike (`distinct`, `group`, `find`, `except`, `union`, and `in` against a list of such values), on any thread. Building and freeing a deep value are not limited either.
- **May stop with a `limit` error:** operations that walk a value level by level stop once the running thread's stack is nearly used up. These are formatting (`format`, `show`, `repr`, the REPL), element-wise arithmetic and comparison (`==`, `+`, `neg`, `not`...), `identical`, `in` over a list's cells, and `as`. `println` has no error to give, so it prints `...` for the part nested too deep. How deep they reach first depends on the build and on the thread's stack: tens of thousands of levels in an optimized build on the main thread.
- **Fixed limit of 512 levels:** serialisation (`ser`, an IPC message or reply, the journal) and saving a list column refuse a value nested deeper than 512 levels with `limit`. That is the depth `de` reads, so whatever `ser` writes, `de` reads back.
- **Queries:** a query whose expressions nest deeper than 1024 levels (built at run time and passed to `select`, `window`, `update` or `delete` through `eval`) is refused with `limit`. That is the deepest text the parser reads. A `select` output with no effect that could read a column whole (a whole-column verb such as `reverse`, a helper call, or an `if` whose condition holds one) more than 64 levels down is refused with `limit` too, and so is such an `if` in an `update`, rather than read row by row ([select](../queries/select.md)). On a thread with a small stack, a query with an effect can be refused earlier than one without, before the effect runs. A query that a helper runs is not covered by that early check ([nesting depth](../language/syntax.md#lists)).

### Values that repeat their parts

A value can hold the same list, dict or table at several positions, and code can repeat that on every level, e.g. `(times n (set L (list L L)))`: after 60 rounds `L` is 61 lists, but there are 2^60 paths through it. Operations stay fast on such a value:

- **Answered once per part:** comparing and hashing as keys (`distinct`, `group`, `by:`, `in`, `except`, `union`, `sect`, `find`), `identical`, element-wise arithmetic, comparison and logic (`==`, `+`, `neg`, `not`, `and`, `or`...) and `in` / `not-in` over a list's cells work out a repeated part once and reuse the answer, so their time grows with the parts, not with the paths. An element-wise result repeats its parts as the operand does.
- **Repeated output is budgeted:** operations that write a value out in full cannot share a part, so each time they meet a shared part again they write it out again. These are serialisation (`ser`, an IPC reply, `.log.write`), `.json.format`, formatting and printing (`format`, `show`, `repr`, `print`, `println`, the REPL), saving a list column, and the conversions that copy string atoms one cell at a time into a string or a string vector (`table`'s string column, `(as 'STR ...)`, `map` collecting string results, `raze` of strings). The rule: **a value may repeat shared parts up to 1 GiB of extra output per operation.** The journal snapshot (`.log.snapshot`) is the server's own data and is not budgeted: a value bound under several names is saved once per name, whatever its size. One call is one operation: the values of one `format`, `print`, `println` or `show` share one budget, and a part written for one of them and again for another counts as written again. What counts is what the operation really writes while it writes a shared list, dict, table, vector or string again: its bytes for `ser` and a saved column, its text for the text writers (a symbol's name, a string's characters, a number as printed). Writing a part the first time is never counted, so a value without sharing is written whatever its size, and a list of a million references to one small record, or twenty thousand references to a record of a few hundred cells, is written as usual. `ser`, an IPC reply, the journal and a column save know their sizes before they write, so past 1 GiB they fail with `limit` and write nothing. The text writers first count, at the first repeat they meet, at least one character for each cell written again (a string's or symbol's characters in full); when that lower bound already passes 1 GiB they fail with `limit` before writing anything. Otherwise they count as they write and stop with `limit` once 1 GiB has been written again, so a value whose repeats are short in cells but long in text (a vector of numbers repeated thousands of times) can stop after `show` has written that much. `print` and `println` hold their output until that lower bound has passed (or for up to 64 MB, past which they take it at once), so a value refused by the lower bound prints nothing; only the count as they write can stop them part way. A set of strings to look up (`in` against a list of strings) copies a shared string once, whatever the number of cells that hold it. A value that shares level after level, or ten thousand references to one large vector or string, passes 1 GiB long before its output would end.

## Tables

A table is a collection of named column vectors, all the same length. Tables are the primary data structure for analytical queries — the target of `select`, `update`, joins, and aggregations.

```lisp
; Create a table with column names and data
ray> (set t (table [sym price qty] (list [AAPL GOOG MSFT] [150.0 140.0 380.0] [100 200 50])))

; Query with select
ray> (select {from:t where: (> price 145.0)})
```

Rayfall tables require distinct, nonempty column names and equal row counts. `table`, `xcol`,
`xcols`, `xkey`, a `select`'s result, a CSV header, a splayed table read from
disk and a table decoded with `de` or over IPC each refuse a repeated name or
an empty one with a `domain` error that names it:

```lisp
ray> (count (table [a b] (list [1] [2])))
1
ray> (table [a b] (list [1] [2 3]))
error: domain: table: all columns must have 1 rows, got 2
ray> (table [a a] (list [1] [2]))
error: domain: table: duplicate column name `a`
```

### Printing a table

`println` prints a table as its dimensions, rows by columns, not its contents. `show` prints the grid the REPL shows for a table, and `(format "%" t)` gives the contents as an expression, with the symbols bare:

```lisp
(set t (table [a b] (list [1 2 3] ['x 'y 'z])))
(println t)               ;; <table 3x2>
(show t)
;; ┌─────┬───────────────────────────────┐
;; │  a  │               b               │
;; │ I64 │              SYM              │
;; ├─────┼───────────────────────────────┤
;; │ 1   │ x                             │
;; │ 2   │ y                             │
;; │ 3   │ z                             │
;; ├─────┴───────────────────────────────┤
;; │ 3 rows (3 shown) 2 columns (2 shown)│
;; └─────────────────────────────────────┘
(println (format "%" t))  ;; (table [a b] (list [1 2 3] [x y z]))
```

A dictionary prints with its contents: `(println (dict ['a 'b] (list 1 2)))` prints `{a:1 b:2}`.

### Internal Structure

A table is a `ray_t` with `type = RAY_TABLE` (98). Internally it contains:

- **Schema** — an I64 vector of symbol IDs, one per column name
- **Columns** — a list of typed vectors, one per column

```c
// C API: add a column to a new table
ray_t* col_vec = ray_vec_new(RAY_I64, 3);      // owned by the caller
if (!col_vec || RAY_IS_ERR(col_vec)) return col_vec; // propagate before use
// ... fill col_vec ...
ray_t* tbl = ray_table_new(3);                 // capacity for 3 columns
tbl = ray_table_add_col(tbl, sym_id, col_vec); // consumes tbl; never consumes col_vec
ray_release(col_vec);                          // drop the caller's ref on every path
if (!tbl || RAY_IS_ERR(tbl)) return tbl;       // propagate failure to the caller

// Access
ray_t* col  = ray_table_get_col(tbl, sym_id); // by name (symbol ID)
ray_t* col0 = ray_table_get_col_idx(tbl, 0);  // by position
int64_t nr  = ray_table_nrows(tbl);           // row count
int64_t nc  = ray_table_ncols(tbl);           // column count
ray_t* sch  = ray_table_schema(tbl);          // I64 vec of col name IDs
```

`ray_table_add_col` consumes `tbl` on success and on error: use only the
returned value afterwards. It never consumes `col_vec`. On success the table
holds its own reference to the column; on error it holds none. Either way the
caller still owns its reference, so release `col_vec` right after the call,
before any early return.

Rayfall's `table` rejects columns of unequal length. In C, `ray_table_add_col`
checks that the column is list/vector-like but does not compare row counts
or check for duplicate or empty names. `ray_table_nrows` reads the first
column, so it cannot tell you whether the others match.

### Column Name Management

| C Function | Description |
|---|---|
| `ray_table_col_name(tbl, idx)` | Get symbol ID of column at index |
| `ray_table_set_col_name(tbl, idx, id)` | Rename column at index |
| `ray_table_schema(tbl)` | Get the full schema as an I64 vector |

`ray_table_set_col_name` also allows duplicate and empty names. For
example, swapping two names can temporarily give both columns the same name.
Hold the only reference to the table and use a valid index (an out-of-range
index is a no-op returning `RAY_OK`). Check for `RAY_ERR_OOM`, which leaves the
table unchanged. Keep intermediate states private. Before querying, sharing
or serializing the table, ensure that every name is distinct and nonempty
and all columns have the same row count. Serialization can succeed even
when `de` or the IPC receiver will reject the table with a `domain` error.

## Dictionaries

Dictionaries share the same physical layout as tables — a 2-pointer block (`type = RAY_DICT`, `len = 2`) holding a *keys* container and a *vals* container.  Pair count is `keys->len`; the helpers `ray_dict_keys` / `ray_dict_vals` / `ray_dict_len` / `ray_dict_get` / `ray_dict_upsert` / `ray_dict_remove` wrap the layout.

Supported *keys* shapes:

- A typed vector — any of `RAY_SYM`, `RAY_BOOL`, `RAY_U8`, `RAY_I16`, `RAY_I32`, `RAY_I64`, `RAY_F32`, `RAY_F64`, `RAY_DATE`, `RAY_TIME`, `RAY_TIMESTAMP`, `RAY_STR`, `RAY_GUID`.  Lookup is value-equality; sentinel nulls are honored so `0Nl` doesn't collide with a real `0`.  A probe of another type matches as `atom_eq` compares: a number of any width or a float by value (`(at (dict [1 2 3] [10 20 30]) 2.0)` is `20`), a null a null of a numeric type, and a duration a number, or a `TIME` or `TIMESTAMP` by its time of day, as `==` compares them; any other type misses.  `get`, `remove` and `alter … set` find a key the same way.  A one-column `xkey` keeps its key column typed, so the same holds for a keyed table.
- A `RAY_LIST` of boxed atoms — used for heterogeneous keys (the only shape that can hold both `'sym` and `"str"` keys in the same dict), and the keys of `xgroup` and of a composite `xkey`.  Lookup compares by `atom_eq`, as for typed keys.

Supported *vals* shapes:

- A typed vector when every value shares one atom type.  `ray_dict_new` keeps a typed vals vector it is given, `(read-limits)` returns its `I64` limits this way, and `ser` / `de` keep the shape.  Upserting a key, or removing a key that is present, stores the vals as a `RAY_LIST`; removing a missing key leaves the dict unchanged.

  ```lisp
  ray> (type (value (read-limits)))
  I64
  ray> (type (value (de (ser (read-limits)))))
  I64
  ray> (type (value (remove (read-limits) 'alloc)))
  LIST
  ```
- A `RAY_LIST` when values are heterogeneous, are themselves containers (vectors / dicts / tables / functions), or need to stay unevaluated.  Dict literals always use this shape because the parser leaves expression values unevaluated until probed.  `(dict keys vals)` also always stores a `RAY_LIST`, even for a typed `vals` vector.  `group` returns this shape too: a `RAY_LIST` whose items are `RAY_I64` index vectors, one per distinct key.

The outer values of a `group` result are a `LIST`; each item is an `I64` vector.  A numeric function that wants one vector of numbers rejects the outer list, so apply it to each item:

```lisp
ray> (group [1 1 2])
{1:[0 1] 2:[2]}
ray> (type (value (group [1 1 2])))
LIST
ray> (type (at (value (group [1 1 2])) 0))
I64
ray> (map count (value (group [1 1 2])))
[2 1]
ray> (sum (value (group [1 1 2])))
error: type: sum: list elements must be numeric atoms, got I64 vector; usage: (sum <x: num, atom, vector or list>)
ray> (type (value (dict ['a 'b] [1 2])))
LIST
```

The `{…}` literal is the convenient surface but is narrower than the API.  The parser only emits two key shapes:

- Bareword keys → `RAY_SYM` vec.  Identifier characters (letters, digits, `_`, `-`) are *all* interned as symbols — so `{1: "a"}` looks like an integer-keyed dict but actually stores the symbol named `"1"`, and `(at d 1)` with an `i64` atom will *miss*.
- Quoted-string keys → `RAY_STR` vec.  A mix of bareword and quoted keys in the same literal falls back to a `RAY_LIST` of boxed atoms.

Rayfall dictionaries require distinct keys. `dict`, the `{…}` literal and a dict decoded with `de` or
over IPC refuse a key equal to an earlier one, equal as a lookup compares them
(a null equals a null, `-0.0` equals `0.0`), and the empty symbol, with a
`domain` error that names the key:

```lisp
ray> (dict [1 2] [10 20])
{1:10 2:20}
ray> {a: 1 a: 2}
error: domain: dict: duplicate key `a`
ray> (dict [1 2 1] [10 20 30])
error: domain: dict: duplicate key 1
```

In C, `ray_dict_new` consumes both inputs even on failure. It checks that
both are lists or vectors with equal counts, but leaves key validation to
the caller. Exclude the empty symbol and ensure keys are distinct under
lookup equality. For example, `[1 2]` and `[10 20]` form a valid dictionary,
but replacing the keys with `[1 1]` can produce a dictionary that serializes
successfully and fails with `domain` on decode (`de` or IPC).

To build a dict whose keys are real `RAY_I64` / `RAY_GUID` / temporal values — i.e. ones a numeric or temporal lookup atom will actually match, a number of another width included — use `(dict keys vals)` with an explicitly typed keys vector or call `ray_dict_new` from C.  `==` of two dicts whose keys differ in type matches their keys as `atom_eq` does.

```lisp
; Dictionary literal (curly braces)
ray> {name: "Alice" age: 30 active: true}
{name:"Alice" age:30 active:true}

; Access by key
ray> (set d {x: 10 y: 20})
ray> (get d 'x)
10
```

`(alter 'name set key val)` amends a global dict binding by key.  An existing key gets the new value and a missing key is added.  A vector of keys sets each one: if `val` is a vector or list of the same length, the values are assigned pairwise, otherwise `val` goes to every key.  Another binding that shares the dict keeps its old contents.

```lisp
ray> (set d (dict [1 2] [10 20]))
ray> (alter 'd set 1 99)
ray> (alter 'd set 3 30)
ray> d
{1:99 2:20 3:30}
ray> (alter 'd set [2 4] [0 40])
ray> d
{1:99 2:0 3:30 4:40}
```

Dictionaries are used extensively in Rayfall for passing named arguments to query forms like `select` and `update`:

```lisp
; The select argument is a dictionary
ray> (set t2 (table [x y] (list [1 2 3] [A B C])))
ray> (select {from:t2 where: (> x 1) x:x x2: (* x x)})
```

## Selection Bitmaps (RAY_SEL)

A selection bitmap is a lazy filter representation used internally by the query optimizer and executor. Instead of materializing filtered rows into a new vector, Rayforce tracks which rows pass the filter as a compact bitmap.

### Segment Flags

Selections are organized in segments matching the morsel size (1024 elements). Each segment carries a flag that enables fast short-circuiting:

| Flag | Constant | Meaning |
|---|---|---|
| **NONE** | `RAY_SEL_NONE` (0) | All bits zero — skip entire morsel, no rows pass |
| **ALL** | `RAY_SEL_ALL` (1) | All bits one — process without checking bitmap |
| **MIX** | `RAY_SEL_MIX` (2) | Mixed bits — must check bitmap per row |

!!! note "Why lazy?"
    Selection bitmaps avoid materializing intermediate results during predicate evaluation. The optimizer can push selections backward through `OP_EXPAND` chains (sideways information passing) and compose multiple predicates by ANDing bitmaps — all without copying data.

### Block Layout

A `RAY_SEL` object has `type = 14` and a variable-size layout in its `data[]` region:

- **Segment flags** — one `uint8_t` per morsel (NONE/ALL/MIX)
- **Segment popcounts** — one `int32_t` per morsel (number of set bits)
- **Bit arrays** — 16 `uint64_t` words per morsel (1024 bits)

```c
// C API: bitmap manipulation
RAY_SEL_BIT_TEST(bits, row);   // test if row passes
RAY_SEL_BIT_SET(bits, row);    // mark row as passing
RAY_SEL_BIT_CLR(bits, row);    // mark row as filtered

// Convert a BOOL vector to a selection bitmap
ray_t* sel = ray_sel_from_pred(bool_vec);
```

## Partitioned Columns

Partitioned tables split data across multiple segments (typically by date). Each column in a partitioned table uses a **parted type** that wraps multiple memory-mapped vector segments into a single logical column.

### Type Encoding

Parted types are encoded as `RAY_PARTED_BASE + base_type`. For example, a partitioned I64 column has type `32 + 5 = 37`. The base type is recovered with `RAY_PARTED_BASETYPE(t)`.

| Constant | Value | Description |
|---|---|---|
| `RAY_PARTED_BASE` | 32 | Base offset for parted types |
| `RAY_MAPCOMMON` | 64 | Virtual partition column (e.g., date) |

### MAPCOMMON

When loading a date-partitioned table, Rayforce creates a virtual `RAY_MAPCOMMON` column. This column does not store actual data — it derives values from the partition directory names (e.g., `2024.01.15/`). Each row in a partition shares the same date value, so the MAPCOMMON column can represent millions of rows with zero per-row storage.

```c
// C API: load a date-partitioned table
ray_t* trades = ray_part_load("db", "trades");

// The 'date' column is MAPCOMMON — derived from directory names
// Queries that filter on date trigger partition pruning
```

!!! note "Partition pruning"
    The optimizer recognizes filters on MAPCOMMON columns and eliminates entire partitions from the scan — skipping their memory-mapped segments entirely. A query filtering on a single date in a year of data reads only 1/365th of the files.
