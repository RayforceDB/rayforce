# Syntax & Types

Rayfall is a Lisp-like query language with prefix notation, rich scalar types, columnar vectors, and first-class tables. The parser produces `ray_t` objects directly with no separate AST.

Runtime semantics that are not literal syntax — evaluation of vector literals, scoping (`set` vs `let`), null comparison rules, and the f64 print paths — are summarized in the REPL with `:syntax semantics`.

## Atoms

Atoms are scalar values. Rayfall supports a wide range of types, each with a distinct literal syntax.

### Integers

64-bit signed integers by default. Suffixed variants available for narrower types.

```lisp
42          ; i64 (default)
-17         ; negative
0           ; zero
1000000     ; no separators needed
```

I64 `+`, `-`, `*`, `sum`, and `sums` use wrapping arithmetic, including their
vector and query forms. The result wraps modulo 2^64 and is interpreted as a
signed I64; it does not raise an overflow error. The minimum I64 bit pattern
is reserved for the null sentinel. For atoms, a wrapped result equal to that
pattern is the null `0Nl`: `(+ 9223372036854775807 2)` is
`-9223372036854775807`, while `(+ 9223372036854775807 1)` is `0Nl`. Vector and
query results (including `sums` and a `select` column) land on the same bit
pattern but are not flagged as null: `(nil? (+ [9223372036854775807] 1))` is
`[false]` even though the element prints as `-9223372036854775808`. Do not
rely on `nil?` to detect overflow in vectors; see
[#841](https://github.com/RayforceDB/rayforce/issues/841).

Casting an out-of-range F64 with `as 'I64` clamps to the nearest non-null I64
bound: `(as 'I64 1e19)` is `9223372036854775807`, and
`(as 'I64 -1e19)` is `-9223372036854775807`. These operations do not detect
overflow; check bounds explicitly when a wrapped or clamped value is not
acceptable for the application.

### Floats

64-bit IEEE 754 double-precision floating point.

```lisp
3.14        ; standard float
-0.5        ; negative float
1e6         ; scientific notation
2.5e-3      ; small value
```

F64 and F32 have no infinity values or infinity literals. Non-finite results
(positive or negative infinity and NaN) become the floating null, `0Nf` or
`0Ne`; for atoms and the element-wise vector kernels `nil?` reports true for
them. For example, `(/ 1 0)` and `(exp 1000)` both return `0Nf`, and
`(+ 3e38e 3e38e)` returns `0Ne`. The same holds for a constant output of a
`select` or `update`: `(select {r: (log 0.0) from: t})` gives a column of
`0Nf`. An aggregate whose answer overflows although its inputs are finite
gives the null too, in a direct call and in a `select` alike:
`(med [1e308 1e308])` and `(quantile [-1e308 1e308] 0.5)` are `0Nf`. An overflow therefore cannot be distinguished
from missing data after the operation. Check inputs or bounds before the
operation if that distinction matters.

An infinity that arrives from outside becomes the null where it enters: in `de`
and everything that reads serialized data (an IPC message, the journal, an
object file), and in the Parquet reader (`.parquet.read`, `.parquet.scan`,
`.parquet.each` and the `.parquet.splayed` / `.parquet.parted` imports). F64
gives `0Nf`, F32 `0Ne`, and the vector is flagged as holding nulls. CSV import
and casts from text already read `inf` and an out-of-range number as the null.
Splayed and parted column files, LIST columns included, are read as stored,
so one written by an older build can still hold an infinity: a direct call
and a `select` over it see the infinity. Re-importing or rewriting the table
cleans it (see
[Float infinity compatibility](../storage/index.md#float-infinity-compatibility)).

One exception: not every vector kernel flags the null it produces.
`(sums [1e308 1e308])` prints `[1.00e+308 nan]` and
`(nil? (sums [1e308 1e308]))` is `[false false]`, although
`(nil? (at (sums [1e308 1e308]) 1))` is true. This is the same class of
problem as the I64 case in
[#841](https://github.com/RayforceDB/rayforce/issues/841).

### Booleans

```lisp
true        ; boolean true
false       ; boolean false
```

### Symbols

Symbols are interned identifiers used for column names, dictionary keys, and categorical data. Prefix with a single quote to create a literal symbol.

A symbol literal runs over letters, digits, `_`, `.` and `-`. A symbol, keyword, name or number cannot be directly followed by a quote, a colon, or another name or number character: `['a:1]` is a parse error rather than the two symbols `a` and `1`, and `0Na` is not `0` followed by `Na`. A symbol that must contain a colon is built from a string, `(as 'symbol "a:1")`.

```lisp
'AAPL       ; symbol atom
'price      ; used as column reference
'hello      ; any alphanumeric + hyphens
```

### Strings

Double-quoted character sequences. Two internal representations: short strings (up to 12 bytes) stored inline, longer strings in a per-vector pool.

```lisp
"hello"             ; inline short string
"hello world!"      ; still inline (12 bytes)
"a longer string"   ; pool-allocated
```

### Dates

Date literals use dot-separated year.month.day format. Stored as days since 2000-01-01 (i32).

```lisp
2024.01.15  ; January 15, 2024
2023.12.31  ; December 31, 2023
```

The month must be `1`-`12` and the day `1`-`31`; anything outside those
ranges is a parse error (e.g. `2024.13.01` or `2024.01.00`). A day past the
end of its month is normalized by the calendar rather than rejected, so
`2024.02.30` parses as `2024.03.01`.

### Times

Time-of-day literals in HH:MM:SS.mmm format. Stored as milliseconds since midnight (i32).
Values past 24 hours and negative values are valid; for the range, and what an
out-of-range result becomes, see [Date/Time types](../guides/types.md#date-time).

```lisp
09:30:00.000  ; 9:30 AM
14:15:30.500  ; 2:15:30.5 PM
```

A time literal has two hour digits, `00`-`99`, and two digits each for
minutes and seconds. Minutes and seconds past `59` carry into the next unit,
the way a day past the end of its month does for dates, so `01:60:00.000`
parses as `02:00:00.000`. A leading `-` makes the time negative
(`-01:00:00.000`). The fractional part is optional (`09:30:00` is
`09:30:00.000`) and is a decimal fraction of a second: one to three digits are
padded (`09:30:00.5` is `09:30:00.500`), and digits past the third are
dropped. A timestamp literal, the string cast `(as 'time "...")` and the CSV
reader read it the same way. Times beyond `99:59:59.999` come from arithmetic
or from `(as 'TIME <ms>)`: `(as 'TIME 2147483647)` is `596:31:23.647`.

### Timestamps

Full date+time with nanosecond precision. Stored as nanoseconds since 2000-01-01 (i64). Literal form uses `D` as the date/time separator and requires a fractional-seconds suffix:

```lisp
2024.01.15D09:30:00.000            ; date + time (ms)
2024.01.15D09:30:00.000000000      ; date + time (ns)
```

The date part follows the date rules above. The time part is stricter than a
time literal: hours `00`-`23` and minutes and seconds `00`-`59`, anything else
being a parse error; no leading `-`; and the fractional part is required, with
one to nine digits read as a decimal fraction (`.5` is half a second; digits
past the ninth are dropped). Because the value is a 64-bit nanosecond count
from the epoch, timestamps only span roughly ±292 years around 2000: from
`1707.09.22D00:12:43.145224193` to `2292.04.10D23:47:16.854775807` (the minimum
`int64` is the null). The first and last day are only partly inside it; an
instant outside that range is a parse error, never a wrapped value.

### GUIDs

128-bit globally unique identifiers.

```lisp
(guid 1)   ; generate one GUID
```

### Null Values

Nulls are sentinel-encoded directly in the column payload — `INT64_MIN`
for `i64`, `NaN` for `f64`, and the type-correct reserved value for each
other type (there is no separate null bitmap). The `HAS_NULLS` attribute
is a fast "may contain nulls" hint. Typed null literals produce the
sentinel for their type:

```lisp
0Nl   ; i64 null
0Ni   ; i32 null
0Nh   ; i16 null
0Nf   ; f64 null
0Ne   ; f32 null
0Ng   ; guid null (the all-zero GUID)
0Nd   ; date null
0Nt   ; time null
0Np   ; timestamp null
(nil? 0Nl)   ; true
```

Symbols have no `0N` null literal (there is no `0Ns`). Their null is the
empty symbol, written as a lone quote `'`, and it works wherever a symbol
does: `(set s ')`, `(take ' 3)` is `[' ' ']`, `[a ' b]`, `{k: '}`. It prints as
`'` too, so a printed vector reads back as the same value. The symbol `null`
is an ordinary symbol, not the null.

`nil?` is element-wise: given a vector or a list it returns a `B8` vector with
one entry per element, so `(where (nil? v))` and `(sum (as 'I64 (nil? v)))`
work without a `map`. An atom answers for itself, and so does any other
container (a table or a dict is never null). Inside `select` and `update`
expressions, `(nil? col)` lowers to the DAG null-check opcode, which gives the
same per-row answer and can be used directly in `where:` predicates and
projections.

```lisp
(nil? [1 0N 3])   ; [false true false]
(nil? [a ' b])    ; [false true false]  — the empty symbol is SYM's null
```

## Vectors

Vectors are homogeneous, typed, columnar arrays. Created with square brackets. The type comes from the element literals (see [Typed vector literals](#typed-vector-literals)).

```lisp
[1 2 3 4 5]         ; i64 vector
[1.5 2.7 3.9]       ; f64 vector
[true false true]   ; boolean vector
[AAPL GOOG MSFT]    ; symbol vector
["hello" "world"]   ; string vector
```

Vector operations are morsel-driven, processing 1024 elements at a time for cache efficiency.

### Typed vector literals

Each element of a vector literal is parsed as its own literal, so `[1h 2h 3h]`
is an `I16` vector. Two rules let a literal mix element spellings:

- Unsuffixed integers and floats promote to `F64`: `[1 2 3.0]` and `[1.5 2 3]`
  are `F64` vectors.
- A final `h`, `i` or `e` suffix types the whole vector: `[1 2 3h]` is
  `[1h 2h 3h]`, `[1 2 3i]` is `[1i 2i 3i]`, and `[1 2 3e]` is `[1e 2e 3e]`.
  The last element may be a typed null: `[1 0Nh]` is `[1h 0Nh]`.

Under a final suffix every earlier element is an unsuffixed integer or float,
the bare null `0N`, or a literal of the suffix's own type (`[1h 2 3h]`,
`[1 0Nh 3h]`). Anything else is a `domain` error. The comments show each
result as `repr` writes it:

```lisp
[1 2 3h]        ; I16 [1h 2h 3h]
[1 0N 3i]       ; I32 [1i 0Ni 3i]
[1.5 2 3e]      ; F32 [1.5e 2e 3e]
[1h 2i]         ; error: 1h conflicts with the final i
[1i 2 3h]       ; error: 1i conflicts with the final h
[1 0Nl 3h]      ; error: 0Nl is an I64 null
[40000 1h]      ; error: 40000 is out of the I16 range
[-9223372036854775808 1h] ; error: out of range (the I64 null bit pattern)
[1.5 2h]        ; error: a float literal under h or i
[1 2h 3]        ; error: the suffix must be on the last element
```

Under `h` and `i` an integer must fit the type (`-32767..32767` for `I16`,
`-2147483647..2147483647` for `I32`) and a float literal, `2.0` or `1e3`
included, is an error. Under `e` integers and floats narrow as `(as 'F32 ...)`
does, so `[1e39 1e]` saturates its first element to `3.40e+38e`. The suffix is
read on input only: `repr` and the REPL display keep a suffix on every element
(`[1h 2h 3h]`), so saved text reads back with the same type; `format` and
`println` print `h` and `i` elements bare (`[1 2 3]`) and `e` elements with
their suffix (`[1.0e 2.5e]`). `read-value` accepts the same vector grammar
but, as for its scalars, rejects a lossy element: a float past the F32 range
under `e`, or an integer past the I64 range.

### Vector Arithmetic

All arithmetic operators auto-map over vectors (marked `FN_ATOMIC`):

```lisp
(+ [1 2 3] [10 20 30])   ; [11 22 33]
(* [1 2 3] 10)            ; [10 20 30] — scalar broadcast
```

## Lists

Lists are heterogeneous collections of vectors. Created with the `list` function. Used as the data component of tables.

```lisp
(list [1 2 3] [A B C])   ; list of two vectors
```

!!! note "Nesting depth"
    The parser caps recursive nesting of container literals and calls at
    1024 levels. A pathologically deep input (e.g. thousands of nested
    `[` or `(`) is rejected with `parse: nesting too deep, limit 1024`
    rather than overflowing the stack. On a thread whose stack runs out
    first (a small secondary thread, or a sanitizer build, whose frames are
    larger), the parse stops earlier with `parse: nesting too deep for this
    thread's stack`. A query whose expression is nested past what the thread's
    stack holds raises `limit` in the same way. Real queries never
    approach this.

    On a thread whose stack is under about 6 MB (3 MB in a sanitizer
    build), a query with an effect (an `insert`, a `set`, a call of a
    helper that writes) is checked before any of it runs. If its text nests
    deeper than a cautious estimate of what the rest of the stack can plan,
    it raises `limit` and its effect has not happened. The estimate errs
    on the safe side, so such a query is refused at a shallower depth than
    the same query without the effect, which runs on until the stack
    actually runs out. Where the query would run its effect before it has
    planned the rest (an `update` reads its outputs one at a time, and a
    `do` written in an output runs once before the outputs are planned),
    its outputs without an effect are also planned first, so a build whose
    frames outgrow the estimate still refuses the query before the effect
    ([#3455](https://github.com/RayforceDB/rayforce/issues/3455)). In a
    sanitizer build or one without optimization, a `select` with an effect
    plans its other parts first: its `by:` key, its `where:`, the parts of
    the effect's own output that have none, and a `select` written in
    another output; and it checks that the walk the engine makes over each
    of them after the effect fits in the stack that is left
    ([#3464](https://github.com/RayforceDB/rayforce/issues/3464)). In one
    optimized x86_64 build, a `select` with an `insert` was refused past
    14 levels on a 256 KB thread, where the same `select` without it
    answered to 26 levels; on a 1 MB thread the depths were 190 and 242.
    These figures change with the compiler, the build flags and the
    architecture, so treat them as examples, not as limits to rely on.
    The 8 MB main thread is not affected, and on a platform that does not
    report a thread's stack bounds there is no early check.

    A `select`, `update`, `delete` or `window` with an effect also needs
    the whole room the engine keeps for itself (a grouping's tables, the
    executor's walk) free when it begins, or it raises `limit` before its
    effect; a query without one asks only for as much of that room as half
    the stack holds, as before
    ([#3464](https://github.com/RayforceDB/rayforce/issues/3464)). So on a
    small thread a query with an effect needs more stack than the same
    query without one, even when it is shallow. In one optimized x86_64
    build, a shallow `select` with an `insert` answers from a 368 KB
    thread (192 KB before #3464), one with the `insert` in `where:` from
    368 KB (200 KB), an `update` with one from 360 KB (192 KB), a `delete`
    with one in `where:` from 360 KB (200 KB) and a grouped `select` with
    one from 368 KB (216 KB), where the same `select` without the effect
    answers from 144 KB, and grouped from 208 KB. A 512 KB thread, the
    default for a secondary thread on macOS, answers all of them. In an
    x86_64 build under clang's AddressSanitizer at `-O0`, a shallow
    `select`, `update` or `delete` with an `insert` answers from 768 KB
    and a grouped `select` with one from 1152 KB, where without the effect
    both already answer on 512 KB. To run such a query on a small thread, give
    the thread a larger stack, or run the effect apart from the query.

    The check reads only the query's own text and the helpers it calls.
    It does not cover a query that a helper runs: if an outer query has
    already run an effect and then calls a helper whose `select` is nested
    too deep for the stack that is left, that inner `select` raises `limit`
    after the effect, and the effect stays. For example, with `h` a helper
    that runs a deeply nested `select`,
    `(update {a: (count (insert 'L (list 9 9))) b: (h 0) from: T})`
    can fail with `limit` on a small stack after the row has been inserted
    into `L`. On a small thread, keep deep queries out of helpers that
    effectful queries call, or run the effect separately.

    The early check is about the stack alone. On any stack, an expression
    nested past the evaluator's own limit of 512 nested evaluations raises
    `limit` while it runs, in a query or not, after whatever ran before it.

## Tables

Tables are the core data structure in Rayforce. A table is a vector of column names paired with a list of column vectors. All column vectors must have the same length.

```lisp
; Create a table with explicit column names
(set trades (table
  [sym price size]
  (list
    [AAPL GOOG MSFT]
    [150.5 2800.0 300.2]
    [100 50 200])))

; Access column names
(key trades)     ; [sym price size]

; Access column data
(value trades)   ; list of 3 vectors
```

## Dictionaries

Dictionaries map keys to values. Created with the `dict` function or with `{key: value}` syntax in query contexts.

```lisp
(set d (dict [a b c] [1 2 3]))
(get d 'a)    ; 1
(key d)       ; [a b c]
(value d)     ; [1 2 3]
```

## Function Calls

Rayfall uses prefix (Polish) notation. Every expression is either an atom or a parenthesized list where the first element is the function:

```lisp
(+ 1 2)           ; 3
(* (+ 1 2) 3)     ; 9 — nested
(sum [1 2 3])     ; 6
(count [1 2 3])   ; 3
```

### Function Types

Built-in functions fall into three arity categories:

| Type | Arguments | Examples |
|---|---|---|
| **Unary** | Exactly 1 | `sum`, `count`, `not`, `neg`, `type` |
| **Binary** | Exactly 2 | `+`, `-`, `set`, `take`, `at` |
| **Variadic** | 1 or more | `if`, `do`, `fn`, `select`, `list` |

### Function Flags

| Flag | Behavior |
|---|---|
| `FN_ATOMIC` | Auto-maps element-wise over vectors. `(+ [1 2] [3 4])` yields `[4 6]`. |
| `FN_AGGR` | Aggregation function. Reduces a vector to a scalar. `(sum [1 2 3])` yields `6`. |
| `FN_SPECIAL_FORM` | Arguments are not evaluated before being passed. Used by `set`, `if`, `fn`, `select`. |

## Quoting

The single quote `'` prevents evaluation, creating a symbol atom. Useful for column references and dictionary keys:

```lisp
'price            ; symbol, not a variable lookup
(quote (+ 1 2))   ; returns the unevaluated list (+ 1 2)
(quote price)     ; a bare name becomes a literal symbol, equal to 'price
```

`quote` returns its argument unevaluated. When the argument is a bare name, the result is a literal symbol — `(quote name)` is equal to the tick form `'name`. Such a literal symbol, when it names a from-table column, resolves to that column during query evaluation. This is how the dynamic-query idiom works: a query assembled as data evaluates `(quote name)` to the literal symbol `'name` during construction, and that symbol resolves to the column when the query runs (see [IPC](../storage/ipc.md)). Inside a query, the tick form `'name` and a bare `name` resolve the same way.

An inline `(quote name)` node written directly inside a query expression is
different: it keeps a literal symbol even when a column has that name (see
[Select](../queries/select.md)). In the dynamic-query idiom above, `quote`
was evaluated while constructing the query as data, before query evaluation.


## Comments

Line comments start with a semicolon and extend to the end of the line:

```lisp
; This is a comment
(+ 1 2)  ; inline comment
```

## Control Flow

### Conditional: `if`

Evaluates the condition and returns the true or false branch. Supports `if/then/else` chaining:

```lisp
(set x 75)
(if (> x 0) "positive" "non-positive")

; Multi-branch
(if (> x 100) "high"
    (> x 50)  "mid"
              "low")
```

### Sequential Execution: `do`

Evaluates multiple expressions in order, returning the last result:

```lisp
(do
  (set x 10)
  (set y 20)
  (+ x y))    ; 30
```

Inside a query, a `do` of several forms runs its earlier forms once per query,
in order, over the selected rows (after `where:`), and its last form is planned
as if it stood alone, seeing the names their `let`s bind. A `do` in an `if` arm,
a later `and`/`or` argument, a `try` or a helper's body is evaluated where it
stands, each time that code runs (see
[`do` inside a query](control-flow.md#do-inside-a-query)).

### Variable Binding: `set` and `let`

```lisp
(set x 42)        ; global binding
(let y (+ x 1))   ; local binding
```

Both return the value they bind: `(set x 42)` is `42`. Over IPC that value is the reply to `.ipc.send`, so a remote assignment of a large value sends it back whole; `(do (set x expr) null)` replies `null` instead (see [Remote assignments](../namespaces/ipc.md#remote-assignments)).

### Dotted Namespaces

A symbol whose name contains one or more `.` is a *dotted* symbol — it names a path through nested dictionaries rather than a single global binding. `set` auto-creates the intermediate dicts on write, and read/delete traverse them with copy-on-write semantics so other references to the enclosing dict see their old value.

```lisp
; Write a nested namespace — intermediate dicts are created automatically
(set math.pi 3.14159)
(set math.e  2.71828)
(set cfg.db.host "localhost")
(set cfg.db.port 5432)

; Read walks the path segment by segment
math.pi          ; 3.14159
cfg.db.host      ; "localhost"

; Deleting a leaf cascades: cfg.db becomes empty, then cfg.db is itself removed
(del cfg.db.host)
(del cfg.db.port)
(nil? (resolve 'cfg.db))   ; true
```

When a dotted path lands on a **temporal** value (DATE / TIME / TIMESTAMP atom or vector), the trailing segment dispatches through the temporal extraction API instead of looking for a dict key. This lets you reach calendar fields uniformly:

```lisp
(set d 2024.03.15)
d.yyyy           ; 2024
d.mm             ; 3
d.dd             ; 15
d.dow            ; 5   (ISO: Mon=1..Sun=7)

; Vector of dates — the whole column is lifted
(set ds [2024.01.01 2024.06.15 2024.12.31])
ds.yyyy          ; [2024 2024 2024]
ds.doy           ; [1 167 366]

; Inside a table, col.yyyy resolves against the column vector
(set ts_table (table [Ts]
  (list [2024.01.01D10:00:00.000 2024.01.01D11:00:00.000])))
(select {from: ts_table by: Ts.date})   ; group by day
(select {from: ts_table by: Ts.hh})     ; group by hour of day
```

Recognised temporal segments: `yyyy`, `mm`, `dd`, `hh`, `minute`, `ss`, `dow`, `doy`, plus `date` and `time`, which answer the whole `date` and the whole `time` of a `timestamp` (a `date` for `.date`, a `time` for `.time`; a `date` is its own `.date` and a `time` its own `.time`; a `.time` of a `date` and a `.date` of a `time` are type errors). Null input rows propagate to null output rows — the null sentinel bit pattern is not decoded as a bogus calendar value.

Any other one-argument builtin a segment names is applied the same way, as its direct call: `v.neg` is `(neg v)` and `v.count` is `(count v)`. A segment whose builtin raises leaves the name undefined, except a builtin a restricted connection may not call, which raises `access` as its direct call does (see [-U](../storage/ipc.md#-u-password-restricted-mode)). A segment named like a lambda's parameter or a `let` in scope calls what that name holds there, as its direct call does: `((fn [dd] d.dd) count)` is `(count d)`, and the name is undefined when the binding holds no function that takes one argument; it never reaches past the binding to the global of the same name ([#2559](https://github.com/RayforceDB/rayforce/issues/2559)). A column of a query named like an accessor does not hide the accessor: `d.dd` over a table with a `dd` column is still the day of `d`.

Inside a query, the truncation units are dotted segments too: `ts.year`, `ts.quarter`, `ts.month`, `ts.week`, `ts.day`, `ts.hour` and `ts.second` floor to the start of the unit and keep the column's type (see [Calendar/Clock Truncation](functions.md#calendarclock-truncation)). At top level, `(trunc 'month d)` is the spelling.

Inside a `select` or an `update`, a dotted name whose first segment a `let` binds, in a lambda written in the query or in the query's own `do`, reads through that `let`, as the same lambda named as a helper and its direct call do: `(select {r: ((fn [z] (let ns {k: 10}) (+ z ns.k)) v) from: t})` adds 10 to each row, whatever a global `ns` holds. A segment that calls a builtin runs where the direct call runs it, so one in an `if` arm the rows never take runs nothing ([#2549](https://github.com/RayforceDB/rayforce/issues/2549)). As a call's head, such a name calls the `let`'s member as the direct call does: with `D` holding `{Madd: mul}`, `(select {r: (do (let ns D) (ns.Madd v 2)) from: t})` multiplies each row by 2 ([#2544](https://github.com/RayforceDB/rayforce/issues/2544)). A segment past the first named like such a `let`, or like a parameter of a lambda written in the query, calls what that name holds, as `(seg head)` written in the same place does: `(select {r: (do (let dd count) d.dd) from: t})` is `(select {r: (do (let dd count) (dd d)) from: t})`, and the name is undefined when the binding holds no function that takes one argument; a member of the head's value of that name is still read first ([#2567](https://github.com/RayforceDB/rayforce/issues/2567)). The same holds for a query in a lambda's body, or a helper's, whose parameter or `let` names the segment, a column head included: in `((fn [dd] (select {r: c.dd from: t})) count)` the segment calls `count` over the column `c` as `(dd c)` does, not the day-of-month accessor. Below an aggregate such as `sum` or `count`, a segment named like a parameter or a `let` of a lambda written in the query calls what that name holds too, as the same lambda named as a helper does: in `(select {r: ((fn [dd] (count c.dd)) 5) from: t})` the name is undefined. Otherwise, below an aggregate, and in a lambda written inside the `do`, a dotted name still reads the global of its first segment's name and of its segments' names, as a call of the aggregate's argument there is read over the whole column: write `(at ns 'k)` or `(seg head)` there to read the `let`.

### Reserved `.*` Namespace

Symbols whose name starts with `.` are a reserved system namespace populated at startup by builtin registration. Typing one of these at the REPL returns the namespace dict for introspection:

```lisp
.sys     ; {gc:<.sys.gc> exec:<.sys.exec> info:<.sys.info> mem:<.sys.mem> build:<.sys.build>}
.os      ; {getenv:<.os.getenv> setenv:<.os.setenv>}
.ipc     ; {open:<.ipc.open> close:<.ipc.close> send:<.ipc.send>}
.csv     ; {read:<.csv.read> write:<.csv.write>}
```

Ordinary `.`-prefixed names are protected: `set`, `let`, lambda parameters,
and `del` refuse them with `error: reserve`. The five designated `.ipc.on.*`
[connection-hook slots](../storage/ipc-hooks.md) are an exception: `set` can
install a hook and `del` can clear it. Parameters still cannot use reserved
names.

The reservation covers dict keys under a system namespace too: the system gives
them meaning, as a dict holding `.parquet.source` is a
[`.parquet.scan`](../namespaces/parquet.md#parquet-scan) descriptor, so user
dicts must not use such keys.

```text
(set .os.foo 1)        ; error: reserve
(let .sys.gc 99)       ; error: reserve
((fn [.sys.gc] .sys.gc) 7)  ; error: reserve (lambda parameter name)
(del .sys.gc)          ; error: reserve: cannot delete reserved binding
```

### Error Handling: `try` / `raise`

```lisp
(try
  (raise "oops")     ; throws an error
  (fn [e] "caught")) ; handler receives error → "caught"

; Unhandled raise: the error code, then the raised value
; (raise "custom error") ; error: domain: custom error
```

## Lambdas & the VM

User-defined functions are created with `fn`. Lambdas compile lazily to bytecode and run in a stack-based computed-goto VM (`ray_vm_t`) with a 1024-slot program stack and return stack.

```lisp
; Named function
(set square (fn [x] (* x x)))
(square 5)    ; 25

; Multi-expression body
(set clamp (fn [x lo hi]
  (if (< x lo) lo
      (> x hi) hi
              x)))

; Anonymous lambda passed to map
(map (fn [x] (* x 2)) [1 2 3])   ; [2 4 6]
```

The VM supports trap frames for `try`/`raise` error handling, ensuring exceptions unwind cleanly through compiled code.

A lambda made inside another function is a closure over the locals visible where it was made. A `fn` literal inside a compiled body is compiled once, as a template, when the enclosing function compiles; every closure made from it shares that bytecode and captures only the enclosing locals its body mentions (all of them when the body uses `eval` or `resolve`), so making a closure costs no compilation and its recursion depth does not shrink with the bindings in scope. Its captures are locals of its own body: a `let` of a captured name rebinds it for that call, a capture (or a parameter or `let`) named like a builtin or a special form is the callee, a parameter shadows a capture of its name, `self` inside a closure is the closure itself, and a caller's local of the same name never stands in for a capture. A `let` that has not run leaves its name unbound, in the body and in a closure made after it, so a read can find a visible interpreted caller's local, the global of that name, or raise a name error. Capture is lexical: a closure captures the bindings of the function it is written in, never a caller's locals. A closure body resolves the names it does not capture when it runs, so a global rebound after the closure was made is seen, and an ordinary local in an interpreted caller's frame can also be seen; a lambda made with nothing captured keeps the builtins it names as they were when it compiled. `eval` and `resolve` inside a compiled body see its locals and captures; their arguments run as part of the body. A lazy value is materialized when captured. A body nested deeper than 2048 levels (built at run time; parsed text stops at 1024), or deeper than what is left of the running thread's stack, is not compiled and runs on the interpreter, whose own depth limit of 512 nested evaluations applies. Every nested evaluation, and every call a builtin such as `map` makes back into a function, also stops with a `limit` error once the running thread's stack is nearly used up, so recursion through a builtin, which no level count covers, ends in that error instead of a crash. A closure made by interpreted code (at the top level, by `eval`, or inside a special form the compiler hands to the tree walker) captures, as a compiled one does, only the locals its body mentions (all of them when the body uses `eval` or `resolve`); a lambda that mentions none is no closure, so `(do (let a 1) (let f (fn [x] (+ x 1))) ...)` makes `f` a plain function, as the same `do` inside a function does ([#2750](https://github.com/RayforceDB/rayforce/issues/2750)). It shares a template too, kept per literal and capture set in a per-thread table of 256 entries, so it is born compiled as well. An entry holds the source text its literal was read from, such as the function that contains it, never the text of a request that only ran that function, and it is dropped when the request that read the literal ends (a string evaluated by the API, a REPL line, a script file, an IPC message), unless a function still holds the literal. A lambda written inside a query keeps the query's rule for quoted symbols. The tree walker evaluates it unless an [iterator](functions.md) can run a private bytecode copy of a plain callback within the same evaluation depth limit.

## Select & Update

The `select` and `update` builtins bridge to the Rayforce DAG executor. They accept a dictionary of options:

### select

```lisp
; Basic filter
(select {from: trades  where: (> price 100)})

; Project specific columns with expressions
(select {from: trades
         sym: sym  notional: (* price size)})

; Group by with aggregation
(select {from: trades
         by:   {sym: sym}
         avg_price: (avg price)
                total_size: (sum size)})
```

### update

```lisp
; Add a computed column
(update {from: trades
          notional: (* price size)})
```

### insert / upsert

`insert` takes the target table and a table of new rows, and returns the
combined table (the two-argument form does not mutate its argument):

```lisp
; Append new rows — returns a table with the extra rows
(insert trades
        (table [sym price size]
               (list [TSLA] [250.0] [300])))
```

For named mutation, `(insert 'trades newrows)` appends to the innermost
visible local or parameter named `trades`, falling back to a global only
when no such local exists. It returns the target symbol. An error never
redirects a local write into a same-named global. The same resolution applies
to `alter`, including dictionary paths rooted in a local:

```lisp
(set collect (fn [rows]
  (let records (table [ts qty] (list (as 'I64 []) (as 'I64 []))))
  (let weights (til 3))
  (insert 'records rows)
  (alter 'weights set 0 99)
  records))
```

A unique ordinary local table can use the same amortized append path as a
unique global table. Unique writable vectors can be amended by `alter set`
without copying. Actual aliases, captured values, slices, mapped storage,
and shared dictionary paths retain copy-on-write isolation. Other operations
retain their existing allocation behavior; named mutation does not promise
that every operation or representation avoids allocation.

This applies when the call's head is the literal `alter` or `insert`, or a
global alias of one, such as `(set ins insert)`, bound when the function is
compiled. A mutator reached through any other head (a parameter, a `let`, a
dotted head, a computed head, or a name unbound at that time) is an ordinary
callee: a quoted target resolves as a global, as before, and a computed
target publishes nothing, whether the function is compiled or left to the
tree walker.

Under a literal head or an alias, a closure with a computed `alter` or
`insert` target retains the enclosing bindings that the target could name,
just as dynamic `eval` or `resolve` does. Constructing the target symbol at
runtime does not redirect a captured local write into a same-named global.
Captures remain values: amending one inside the closure does not change the
enclosing function's binding.

A separately defined function does not gain access to its caller's locals.
Query source columns/aliases are not writable named targets, and a dotted
mutation path must traverse dictionaries rather than table columns or methods.
An unbound target is an error. These rules do not change `upsert`'s existing
contract; for a global target it takes an explicit key count:
`(upsert 'trades 1 newrows)`.

## C API

Rayforce exposes a single public header: `include/rayforce.h`. The core abstraction is `ray_t` — a 32-byte block header. Every object (atom, vector, list, table) is a `ray_t` with data following at byte 32.

### Key Types

| Type | Description |
|---|---|
| `ray_t` | 32-byte universal block header for all objects |
| `ray_err_t` | Error code return type |
| `ray_str_t` | 16-byte string element (inline or pooled) |
| `ray_csr_t` | CSR graph edge storage |
| `ray_rel_t` | Graph relationship (forward + reverse CSR) |
| `ray_arena_t` | Bump allocator for bulk allocations |
| `ray_vm_t` | Bytecode VM for compiled lambdas |

### Error Handling

```c
ray_t* result = ray_eval_str("(+ 1 2)");
if (RAY_IS_ERR(result)) {
    // handle error
}
// RAY_ERR_PTR() to create error pointers
```

### Memory Management

Never use `malloc`/`free`. Use the Rayforce allocator:

```c
ray_t* obj = ray_alloc(size);    // general allocation
ray_release(obj);                 // decrement refcount, free if zero
ray_retain(obj);                  // increment refcount
ray_t* copy = ray_cow(obj);      // copy-on-write
```

## DAG & Execution

The execution pipeline builds a lazy DAG, optimizes it, then executes with fused morsel-driven processing:

```c
// 1. Build lazy DAG
ray_t* g = ray_graph_new(df);
ray_t* filtered = ray_filter(g, predicate);
ray_t* projected = ray_project(g, filtered, cols);

// 2. Execute (optimizer runs automatically)
ray_t* result = ray_execute(g, projected);
```

### Optimizer Passes

1. **Type inference** — propagate types through the DAG
2. **Constant folding** — evaluate compile-time-known expressions
3. **SIP** (Sideways Information Passing) — propagate selection bitmaps backward through expand chains
4. **Factorize** — avoid materializing cross-products with factorized vectors
5. **Predicate pushdown** — move filters closer to data sources
6. **Filter reorder** — rank eligible row-local filters by static selectivity and cost without crossing row-domain barriers
7. **Fusion** — merge adjacent operations into single morsel loops
8. **DCE** (Dead Code Elimination) — remove unused DAG nodes

## CSR Storage

Rayforce stores graph edges in double-indexed Compressed Sparse Row (CSR) format: one forward index (source to destination) and one reverse index (destination to source). Both indices are built simultaneously.

```c
// Build CSR from edge list
ray_csr_t csr;
ray_csr_build(&csr, src_ids, dst_ids, n_edges);

// Persist to disk
ray_csr_save(&csr, "edges");

// Memory-map for zero-copy access
ray_csr_mmap(&csr, "edges");
```

## Graph Algorithms

Available as DAG opcodes, all integrated into the same morsel-driven pipeline:

| Opcode | Algorithm | Description |
|---|---|---|
| `OP_EXPAND` | 1-Hop Expand | Follow edges one step from source nodes |
| `OP_VAR_EXPAND` | BFS | Variable-length path expansion (breadth-first) |
| `OP_SHORTEST_PATH` | Shortest Path | Single-source shortest paths |
| `OP_ASTAR` | A* | Heuristic-guided shortest path |
| `OP_K_SHORTEST` | Yen's K-Shortest | K shortest loopless paths |
| `OP_WCO_JOIN` | LFTJ | Worst-case optimal join (Leapfrog Triejoin) |
| `OP_BETWEENNESS` | Brandes | Betweenness centrality |
| `OP_CLOSENESS` | Closeness | Closeness centrality |
| `OP_CLUSTER_COEFF` | Clustering | Local clustering coefficients |
| `OP_RANDOM_WALK` | Random Walk | Random walks on graph |
| `OP_MST` | Kruskal | Minimum spanning tree |

## Pipeline & Optimizer

The full execution pipeline:

```
Rayfall source
  |  parse (ASCII dispatch table, recursive descent)
  v
ray_t objects (no separate AST)
  |  ray_eval() / bytecode VM
  v
Lazy DAG construction
  |  ray_graph_new() -> ray_scan/ray_add/ray_filter/...
  v
Optimizer (8 passes)
  |  type inference -> constant fold -> SIP -> factorize
  |  -> predicate pushdown -> filter reorder -> fusion -> DCE
  v
Fused morsel-driven executor
  |  bytecode over register slots, 1024 elements per morsel
  v
Result (ray_t)
```

## Memory Model

- **Buddy allocator** with thread-local arenas for contention-free allocation
- **Slab cache** for small, frequently-allocated objects
- **COW ref counting** — `ray_cow()` returns a private copy only when the refcount exceeds 1
- **Arena (bump) allocator** (`ray_arena_t`) for bulk short-lived allocations; blocks carry `RAY_ATTR_ARENA`, making retain/release no-ops
- **Per-VM heaps** — each heap carries a `heap_id` (u16); cross-heap frees enqueue to a lock-free LIFO, reclaimed via `ray_heap_flush_foreign()`

## Files & Partitions

- **Column files** — native binary format for vectors and CSR graphs, supports mmap
- **Sym table** — global string intern table, arena-backed, append-only persistence with file locking
- **CSV loader** — mmap-based, parallel parse, automatic type inference, null handling, sym merge
- **File I/O** — cross-platform locking (flock/LockFileEx), fsync, atomic rename
