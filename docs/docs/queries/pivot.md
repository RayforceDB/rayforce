# Pivot Tables & Window Functions

Reshape data with pivot tables for wide-format aggregation, and compute rolling or windowed calculations over ordered data.

## Pivot

The `pivot` function reshapes long-format data into wide format. It groups by an index column, spreads a pivot column's distinct values into new columns, and fills each cell with an aggregated value.

### Signature

`(pivot table index pivot_col value_col agg_fn)`

Pivot a table to wide format.

- **table** — source table
- **index** — row index column (symbol or vector of symbols for multi-index)
- **pivot_col** — column whose distinct values become new column headers, named as described in [Column names](#column-names). A STR or LIST pivot column, in memory or parted, raises `nyi`
- **value_col** — column to aggregate
- **agg_fn** — aggregation function (`sum`, `avg`, `count`, `min`, `max`, `first`, `last`, `med`, or a custom lambda)

### Basic Pivot

```lisp
(set trades (table [Symbol Side Price Quantity]
    (list [AAPL AAPL GOOG GOOG AAPL GOOG]
          [Buy Sell Buy Sell Buy Buy]
          [150 152 280 282 149 278]
          [100 200 50 75 300 60])))

; Total Quantity by Symbol and Side
(pivot trades 'Symbol 'Side 'Quantity sum)
; Symbol  Buy  Sell
; ------  ---  ----
; AAPL    400   200
; GOOG    110    75
```

### Different Aggregations

```lisp
; Average Price by Symbol and Side
(pivot trades 'Symbol 'Side 'Price avg)
; Symbol   Buy   Sell
; ------  -----  -----
; AAPL    149.5  152.0
; GOOG    279.0  282.0

; Trade Count by Symbol and Side
(pivot trades 'Symbol 'Side 'Quantity count)
; Symbol  Buy  Sell
; ------  ---  ----
; AAPL      2     1
; GOOG      2     1

; Min/Max Price
(pivot trades 'Symbol 'Side 'Price min)
(pivot trades 'Symbol 'Side 'Price max)

; First/Last Price
(pivot trades 'Symbol 'Side 'Price first)
(pivot trades 'Symbol 'Side 'Price last)

; Median Price
(pivot trades 'Symbol 'Side 'Price med)
```

Each cell's value is what the aggregate gives over that cell's rows as a plain vector. So `first` and `last` take the cell's first and last row by position, a null included, for every type, as a direct `(first v)` does. This differs from `select … by:`, which skips nulls.

### Column names

Every aggregation names and orders the value columns by the same rule, whether `pivot` runs as one `OP_PIVOT` node (`sum`, `avg`, `count`, `min`, `max`, `first`, `last`; `first` and `last` of a column that may hold a null run over the rows' numbers and then read each cell's row, so they stay positional) or calls the function per cell (`med`, a lambda):

- A column is named what `(format "%" v)` gives its pivot value `v`: a symbol its name, an integer of any width in decimal, a date, time, timestamp or timespan as such (`2024.01.01`, `09:30:00.000`), an F64 at `%g` precision (`1.5`), an F32 with its `e` (`1.5e`), a U8 as `0x01`, a boolean `true` or `false`, a GUID as its text.
- Rows whose pivot value is null are kept, in one column named by the type's null: `0Nl`, `0Ni`, `0Nf`, `0Nd`, `0Np`, `0Ng`, and so on. The null symbol's column is named `'`, as `format` writes it.
- Columns come in the order their pivot value first appears in the table, a null included; index rows likewise.
- Floats that `%g` writes alike (`1.0000001` and `1.0000002` both give `1`) are named by their shortest round-trip digits instead, as `repr` writes them.
- A name that an index column or an earlier value column already has takes the smallest suffix `_1`, `_2`, ... that no column of the result has: a symbol pivot value `k` next to an index column `k` names the column `k_1`.

```lisp
(set t (table [k p v] (list [a a b] [1 0Nl 1] [10 20 30])))
(pivot t 'k 'p 'v sum)
; k  1   0Nl
; -  --  ---
; a  10  20
; b  30  0Nl

(set t (table [k p v] (list [a a b] ['x 'k 'x] [10 20 30])))
(cols (pivot t 'k 'p 'v sum))    ; [k x k_1]
```

### Custom Aggregation

Pass a lambda for custom aggregation logic:

```lisp
; Sum of squares
(pivot trades 'Symbol 'Side 'Quantity (fn [x] (sum (* x x))))
```

### Multi-index Pivot

Pass a vector of column symbols as the index to create a multi-level row grouping:

```lisp
(set n 12)
(set trades (table [Date Symbol Sector Side Price Quantity]
    (list
        (+ 2024.01.01 (take (til 30) n))
        (take [AAPL GOOG MSFT AMZN] n)
        (take [Tech Tech Tech Retail] n)
        (take [Buy Sell Short] n)
        (+ 150 (til n))
        (* 100 (+ 1 (til n))))))

; Multi-index: Quantity by [Date Symbol] and Side
(pivot trades [Date Symbol] 'Side 'Quantity sum)

; Multi-index: Avg Price by [Sector Symbol] and Side
(pivot trades [Sector Symbol] 'Side 'Price avg)
```

## OP_PIVOT DAG Implementation

Pivot compiles to a single `OP_PIVOT` node in the execution DAG. The implementation uses a single-pass parallel hash aggregation:

1. **Phase 1: Discover pivot values** — Scan the pivot column to collect its distinct values. These become the output column names.
2. **Phase 2: Hash aggregation** — For each morsel, hash the (index, pivot_value) composite key and route the value to the corresponding accumulator. Each output column has its own aggregation state array.
3. **Phase 3: Materialize** — Build the result table with the index column(s) as rows and one column per distinct pivot value, filled with the aggregated results.

!!! note "Single-pass design"
    Unlike the naive approach of grouping then reshaping, `OP_PIVOT` performs aggregation and reshaping in one pass. This avoids materializing the grouped intermediate table and reduces memory pressure for large datasets.

### Supported Aggregations

| Function | Description |
|---|---|
| `sum` | Sum of values <!-- docs-gen: own --> |
| `avg` | Arithmetic mean <!-- docs-gen: own --> |
| `count` | Number of values <!-- docs-gen: own --> |
| `min` | Minimum value <!-- docs-gen: own --> |
| `max` | Maximum value <!-- docs-gen: own --> |
| `first` | First value in group <!-- docs-gen: own --> |
| `last` | Last value in group <!-- docs-gen: own --> |
| `med` | Median value <!-- docs-gen: own --> |
| `dev` | Standard deviation <!-- docs-gen: own --> |
| `(fn [x] ...)` | Custom lambda aggregation |

## Window Functions

Window functions compute values across a set of related rows without collapsing the result. In Rayfall, windowed computations are expressed through `select` with rolling or cumulative expressions.

### Rolling Computations

Running computations like cumulative sums can be computed using the DAG-backed time-series vector helpers directly on column vectors:

```lisp
(set trades (table [Sym Time Price]
    (list [x x x]
          [12:00:01 12:00:04 12:00:06]
          [89.17 70.5 80.54])))

; Cumulative sum on the Price column
(sums (at trades 'Price))
; [89.17 159.67 240.21]

; Three-row trailing sum inside a projection
(select {from: trades
         px3: (msum 3 Price)
         avg3: (mavg 3 Price)})
```

Use `scan` when the accumulator is a custom function. Use `sums`, `avgs`, `mins`, `maxs`, and `prds` for built-in running aggregates, and `msum`, `mavg`, `mmin`, `mmax`, `mcount`, `mvar`, and `mdev` for fixed trailing windows. Constant-window calls are lazy-aware DAG operations and materialize with morsel-based kernels.

When the calculation must restart for each key, use the partitioned `window`
form. A positive `frame:` value is the trailing row count, including the
current row:

```lisp
(window {from: trades
         part: [Sym]
         asc: [Time]
         frame: 3
         funcs: {avg3: (avg Price)}})
```

Use `frame: 'running` for an unbounded cumulative frame and omit `frame:` (or
use `frame: 'whole`) to aggregate over the whole partition. Trailing floating
sums and averages use only values in the current frame. Once a large value
leaves the frame, its rounding error no longer affects later frames.

The result keeps every input column and adds the `funcs:` outputs after them,
in the order written. Give each output a name of its own, one the input table
does not have. An output named like an input column, or like another output, is
a `domain` error that names the column, raised before `frame:` or any function
is read. Earlier releases returned a table with two columns of that name; to
migrate such a query, rename the output:

```lisp
(set t (table [a b] (list [1 2] [3 4])))
(window {from: t asc: 'a funcs: {b: (sum a)}})
; error: domain: window: duplicate column name `b`
(window {from: t asc: 'a funcs: {sum_a: (sum a)}})
; a b sum_a
; ---------
; 1 3 3
; 2 4 3
```

Each of `part:`, `asc:` and `desc:` accepts a single column name or a vector
of names. For one column, `part: k`, `part: 'k` and `part: [k]` are equivalent.

`asc:` and `desc:` name the sort columns, as they do in a `select`: the
clauses are read in the order written, `asc:` sorting ascending and `desc:`
descending:

```lisp
; the latest trade first within each symbol, ties by Price ascending
(window {from: trades
         part: [Sym]
         desc: [Time]
         asc: [Price]
         frame: 'running
         funcs: {total: (sum Price)}})
```

Window `sum` and `avg` raise a `type` error on STR, GUID and LIST columns.
Use `count` to count rows in the frame.

`funcs:` also takes `lag` and `lead`: the value one row back or ahead in the
partition's order, or `n` rows away with a second argument (0 returns the
column unchanged). The result keeps
the value column's type and is null where the partition has no such row.
`frame:` does not bear on them. The count is evaluated once, as the direct
call's argument is: a literal, a global, a call such as `(+ 1 1)` or a
lambda's parameter, with the direct call's errors (`range` below 0, `domain`
for a null or a count that is no integer, `arity` for a third argument); a
count that reads a column of the table is a `domain` error:

```lisp
(set T (table [k o v] (list ['a 'a 'a 'b 'b] [3 1 2 1 2] [30 10 20 1 2])))
(window {from: T
         part: [k]
         asc: [o]
         funcs: {prev: (lag v) next: (lead v) prev2: (lag v 2)}})
; k o v  prev next prev2
; ----------------------
; a 3 30 20   0Nl  10
; a 1 10 0Nl  20   0Nl
; a 2 20 10   30   0Nl
; b 1 1  0Nl  2    0Nl
; b 2 2  1    0Nl  0Nl
```

The `part:` keys group rows as `select`'s `by:` does, for one key or
several: a float `-0.0` is the key `0.0`
([#2170](https://github.com/RayforceDB/rayforce/issues/2170)), every null
or NaN float, F32 or F64, is one key, and two GUIDs are one key when their
bytes are, so an aggregate over a partition reads the rows `by:` puts in
that group ([#2169](https://github.com/RayforceDB/rayforce/issues/2169)).

Two float nulls are one key too, as two integer nulls are.

`funcs:` also takes `rank`, the builtin of that name run over each
partition's rows: a row's 0-based place in the ascending order of the column
within its partition. The rows are read in the partition's order, so rows
equal on the column are placed by `asc:` and `desc:`, and by the table's row
order without them. `frame:` does not bear on it:

```lisp
(set T (table [k v] (list ['a 'a 'a 'b 'b 'b] [5 2 5 4 4 7])))
(window {from: T
         part: [k]
         funcs: {r: (rank v)}})
; k v r
; -----
; a 5 1
; a 2 0
; a 5 2
; b 4 0
; b 4 1
; b 7 2
```

### Rank and Order

```lisp
; Rank prices — double iasc gives dense rank
(set prices [89.17 70.5 80.54])
(iasc (iasc prices))
; [2 0 1]
```

### Grouped Aggregation

Use `by:` with aggregate expressions for per-group computations:

```lisp
(select {from: trades
         by: Sym
         total_price: (sum Price)
         min_price: (min Price)
         max_price: (max Price)})
; Sym  total_price min_price max_price
; ---  ----------- --------- ---------
; x         240.21      70.5     89.17
```
