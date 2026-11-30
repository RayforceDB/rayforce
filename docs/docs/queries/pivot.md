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

Pivot compiles to a single `OP_PIVOT` node in the execution DAG when the aggregation is one of `sum`, `avg`, `count`, `min`, `max`, `first` or `last` and no column is a string. The node runs in two steps:

1. **Aggregate through the group engine** — the node groups by (index columns, pivot column) with the requested aggregate and each group's earliest source row, as `select ... by:` would. The engine picks its own route (dense keys, encoded columns read in place, partitioned work across the pool) and keeps state per group, so the working memory follows the number of (index, pivot value) pairs, not the number of input rows: a 9.4-million-row pivot into 79 columns and about 6,000 cells holds a few megabytes of group state beside its input.
2. **Unstack** — the grouped rows are spread into the result: the index tuples become its rows and the pivot values its columns, both in the order of their earliest source row, whatever order the groups came out in; a cell with no source row is the column type's null, and a group whose pivot value is null makes no column. The value columns have the group engine's result type for the aggregate, as `select ... by:` gives it (`avg` gives `F64`, `count` `I64`, any aggregate of an `F32` column `F64`).

Other aggregations (`med`, `dev`, a lambda) group by (index columns, pivot column) and apply the function to each group's values.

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
         order: [Time]
         frame: 3
         funcs: {avg3: (avg Price)}})
```

Use `frame: 'running` for an unbounded cumulative frame and omit `frame:` (or
use `frame: 'whole`) to aggregate over the whole partition.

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
