# Math, Comparison, Aggregation & Iteration

All numeric, logical, aggregation, ordering, generation, and higher-order operations available in Rayfall. Operations marked `FN_ATOMIC` auto-map over vectors element-wise.

## Opt-in math library { #math-library }

`stdlib/math.rfl` is an opt-in Rayfall library that is not loaded at startup
and creates no global bindings on its own. Load it explicitly with `require`
(cached per real path) or `load` (searches the working directory,
`RAYFORCE_HOME`, and `RAYFORCE_PATH`):

```lisp
(set math (require "stdlib/math.rfl"))
```

The dictionary exports the Rayfall hyperbolic functions `sinh`, `cosh`, and
`tanh`. They use the registered primitives even if application code has
globally rebound those names (interpreted caller locals can still shadow
uncaptured primitives under Rayfall's existing name-resolution rules). Call
elementary builtins such as `sqrt` and `sin`
directly to use their existing bulk query paths.

The hyperbolic functions accept numeric atoms and vectors, return F64, and
propagate nulls. Vector inputs use whole-vector arithmetic and return an F64
vector of the same length. An out-of-range result is `0Nf`.

| Function | Example | Result |
|---|---|---|
| `math.sinh` | `(math.sinh 0)` | `0.0` |
| `math.cosh` | `(math.cosh [0 0Nl])` | `[1.0 0Nf]` |
| `math.tanh` | `(math.tanh [-1000 0 1000])` | `[-1.0 0.0 1.0]` |

For a shorter name within a scope, bind just the entry you use, or run
`examples/rfl/math.rfl`:

```lisp
(do
  (let sinh math.sinh)
  (sinh 1.0))

(select {r: (math.tanh v) from: (table [v] (enlist [-1000 0 1000]))})
```

## Arithmetic

Arithmetic operations work on scalars and auto-map element-wise over vectors. Numeric typed-vector calls and query expressions lower to morsel-based DAG kernels where available.

### Dictionary arithmetic

`+`, `-`, `*`, `/`, `div`, and `%` operate on dictionary values by key in $O(n)$
time. Nonempty dictionaries must have matching key types. The result contains
the left keys in order, followed by keys found only on the right. Missing values
use `0` for `+` and `-`, and `1` for `*`, `/`, `div`, and `%`. Compatible
scalars apply to every value on either side. Values use the usual arithmetic
and null rules, including nested collections.

`wsum` requires two dictionaries (with matching key types) or two numeric
vectors and computes the weighted sum over matching keys (skipping null pairs).
`sum` reduces a non-empty list of dictionaries with `+`.

```lisp
(+ (dict [a b] [1 2]) (dict [b c] [4 3]))     ;; {a:1 b:6 c:3}
(- (dict [a b] [1 2]) (dict [b c] [4 3]))     ;; {a:1 b:-2 c:-3}
(* (dict [a b] [1 2]) (dict [b c] [4 3]))     ;; {a:1 b:8 c:3}
(* 2 (dict [a b] [1 2]))                       ;; {a:2 b:4}
(wsum (dict [a b] [2 3]) (dict [b c] [4 5]))  ;; 12.0
(sum (list {a:1 b:2} {b:3 c:4}))              ;; {a:1 b:5 c:4}
```

### Result types { #result-types }

`+`, `-`, `*`, `div`, `%` and the two-argument `min` and `max` take their result type from one promotion table. It depends only on the two operand types, so swapping the operands gives the same type, and so does every way of evaluating the call: atoms, vectors, an atom beside a vector, and columns in `select`, `select` with `where:`, `select` with `by:` (each group's vector), `update` and `update` with `by:`.

| left \ right | b8 | u8 | i16 | i32 | i64 | f32 | f64 |
|---|---|---|---|---|---|---|---|
| **b8**  | i64 | u8  | i16 | i32 | i64 | f64 | f64 |
| **u8**  | u8  | u8  | i16 | i32 | i64 | f64 | f64 |
| **i16** | i16 | i16 | i16 | i32 | i64 | f64 | f64 |
| **i32** | i32 | i32 | i32 | i32 | i64 | f64 | f64 |
| **i64** | i64 | i64 | i64 | i64 | i64 | f64 | f64 |
| **f32** | f64 | f64 | f64 | f64 | f64 | f32 | f64 |
| **f64** | f64 | f64 | f64 | f64 | f64 | f64 | f64 |

Atoms report the lowercase name (`'i32`), vectors and columns the uppercase one (`'I32`). Read it as three rules:

- among the integers, b8 < u8 < i16 < i32 < i64 and the wider type wins;
- f32 stays f32 only beside another f32. f32 with any other type, an integer of any width included, is f64: `(+ (as 'F32 [1 2]) 1)` is an `F64` vector, so an integer operand is never rounded to f32 precision. f64 with anything is f64;
- two b8 operands give i64 for `+ - * div %` (the cell above) and b8 for `min` and `max`; every other cell is the same for all seven verbs.

`min` and `max` of a TIMESPAN and a number are a TIMESPAN, whichever wins: the number counts nanoseconds (see the [timespan guide](../guides/timespan.md#min-and-max-with-a-number)).

`min` and `max` of two different temporal types compare the two instants or durations in nanoseconds, and each cell is its winner in the winner's own type, the same on every route: atoms, vectors, a vector beside an atom, `select` (with `where:`, and under `by:` each group's cells) and `update` (with the rules below for `where:` and `by:`). A DATE against a TIMESTAMP is a TIMESTAMP, and a DATE against a TIMESPAN is a `type` error. For the other pairs (a TIME against a DATE, a TIMESTAMP or a TIMESPAN, and a TIMESTAMP against a TIMESPAN) the result is a vector of one type when every cell's winner has that type, and otherwise the `LIST` of the cells: `(max (as 'TIME (as 'I32 [86400001 1])) (as 'DATE (as 'I32 [1 1])))` is `(list 24:00:00.001 2000.01.02)`, since one day and one millisecond is later than one day, and one day is later than one millisecond.

`update` stores that `LIST` as a column, as `select` returns it. Under `where:`, an output whose value over the table is a `LIST` of temporal atoms only (nulls included), of two types that mix (a TIME with a DATE, a TIMESTAMP or a TIMESPAN, or a TIMESTAMP with a TIMESPAN), is evaluated a second time, over the rows `where:` keeps, as `select ... where:` reads them: when that is a typed vector and the kept rows' cells all have its type, they are the column, null on the other rows (they replace a column of that type); otherwise the update is the `type` error of a `LIST` under `where:`, as it always was. So kept winners of two types are that error, and so is a `LIST` column, even one holding such atoms, since over the kept rows it is a `LIST` again; any other `LIST`, of strings, symbols, numbers or one temporal type, is not evaluated again and is that error too. The rule reads the value, not the function that made it: a helper answering such a `LIST` itself, `(map f x)` with `f` returning a TIME or a DATE, is judged the same way. With no row kept, the new column is all null, of the type the evaluation over no row gives. The second evaluation happens only for such a `LIST`, never for a typed value, so a helper the output calls runs twice there. Under `by:`, an output whose value over the table is such a `LIST`, whatever expression made it, is also evaluated per group, and a group whose cells all have the type of its own evaluation is a vector of that type, whatever the other groups hold: with `h` returning a TIME or a DATE, a group of `(map h x)` whose cells are all TIME is a TIME vector, not a `LIST` (a helper the output calls runs once over the table and once per group); every other output under `by:` is evaluated over the table and split by group.

Over a nonempty list (a `LIST`, whose cells may be of different types), an atomic builtin maps each cell on its own. What it returns depends on the builtin:

- **`+ - * / % div`** return a `LIST` of the cells' results, each the cell promoted with the other operand (the table above): `(+ (list 1 2.5) 0)` is `(list 1 2.5)`. With every cell of one type it is still a `LIST`: `(+ (list 1 2) 0)` is `(list 1 2)`, which prints as `[1 2]`, not an I64 vector.
- **`min` and `max`** promote each cell the same way, but return a typed vector when every cell's result is an atom of one type: `(min (list 1 2) 1)` is the I64 vector `[1 1]`, while `(min (list 1 2.5) 1)` is `(list 1 1.0)`, an I64 and an F64 cell.
- **The comparisons** (`== != < <= > >=`) return a `B8` vector, whatever the cells: `(== (list 1 2.5) 2.5)` is `[false true]`.
- **A unary one** (`neg`, `abs`, `floor`, `ceil`, ...) returns what `(map f x)` returns: a typed vector when every cell's result is an atom of one type, `(neg (list 1 2))` is `[-1 -2]` and `(sqrt (list 4 2.25))` is `[2.0 1.5]`, and otherwise the `LIST` of the cells' results, each in its own type, in either order of the cells: `(neg (list 1 2.5))` is `(list -1 -2.5)`, as `(- 0 (list 1 2.5))` is. Nothing is converted to the first cell's type. Cells whose results are vectors stay a `LIST` even when the vectors share a type: `(neg (list [1 2] [3 4]))` is a `LIST` of two I64 vectors.
- **Unary against binary:** a unary builtin has no other operand to promote a cell with, so on cells of different integer widths it keeps each width. `(neg (list 1 -3i))` is a list of an I64 `-1` and an I32 `3`, where `(- 0 (list 1 -3i))` is a list of two I64 cells, each promoted with the I64 `0`.

The empty list is the exception to `(map f x)`: `(neg (list))` is an empty I64 vector, where `(map neg (list))` is an empty `LIST`; `abs`, `floor` and `ceil` do the same, and `round`, `sqrt`, `log` and `exp` give an empty F64 vector.

Two operands of one type keep it, and an integer result wraps in that width, as i64 does: `(+ 0xff 0x01)` is `0x00`, `(* 300h 300h)` is `24464`. A result that wraps exactly onto the i16, i32 or i64 minimum is that type's null (`(+ 32767h 1h)` is `0Nh`), and both vector and indexed reads report it as null even if neither input contains a null (see the [types guide](../guides/types.md#implicit-coercion)).

Arithmetic on a string, a symbol or a GUID is a `type` error, in a query as outside one: `(+ 1 "a")` is `cannot add i64 and str`, `(/ "a" 1)` is `cannot divide str by i64`, `(pow 2 "a")` is `pow: expects numeric base and exponent, got i64 and str`. In a query a string column, or a string held by a name, gives the same messages; a string written in the query's text is read as a symbol there (see [Comparison](#comparison)), so `(+ n "a")` in a select is `cannot add i64 and sym`.

Because `update` keeps a column's type, the f64 that f32 with an integer gives does not go back into an f32 column: `(update {f: (+ f 1) from: t})` over an `F32` column `f` is a `type` error. Add an f32 literal, `(+ f 1e)`, or cast the result with `as 'F32` (see [Column types](../queries/select.md#column-types)).

`/`, `pow` and the math functions below always return f64.

```lisp
(type (+ 2h 3i))              ; 'i32
(type (+ [2i] [true]))        ; 'I32
(type (min 2h 3i))            ; 'i32
(type (div [7i] [2h]))        ; 'I32
(type (+ (as 'F32 2.5) 1))    ; 'f64
(type (+ (as 'F32 [1 2]) 1))  ; 'F64
(type (+ 1e 2e))              ; 'f32
(+ true true)                 ; 2
```

### `(+ a b)` — atomic

Addition. Works on integers, floats, dates, and times.

```lisp
(+ 3 4)  ; 7
(+ [1 2 3] 10)  ; [11 12 13]
(+ [1 2 3] [10 20 30])  ; [11 22 33]
```

### `(- a b)` — atomic

Subtraction.

```lisp
(- 10 3)  ; 7
(- [10 20 30] 5)  ; [5 15 25]
```

### `(* a b)` — atomic

Multiplication.

```lisp
(* 3 4)  ; 12
(* [2 3 4] [10 10 10])  ; [20 30 40]
```

### `(/ a b)` — atomic

Division. Always returns f64, even for integer arguments. Use `div` for
integer (floor) division.

```lisp
(/ 10 3)  ; 3.33
(/ 10.0 3)  ; 3.33
```

### `(% a b)` — atomic

Modulo: `a - b * floor(a / b)`, so the result takes the sign of `b`. A
float result is that value rounded once, so it lies in `[0, b)` for a
positive `b` and in `(b, 0]` for a negative one at any magnitude:
`(% 1e300 7.0)` is `1.0`, and a remainder that would round to `b` itself
is `0` (`(% -1e-20 7.0)` is `0.0`). The
result type comes from the [table above](#result-types). A zero divisor
gives null, with one exception kept from u8 byte modulo: an integer result
with a u8 divisor (or a u8 result) gives `0`. A float result of a zero
divisor is always null: `(% 7.5 0x00)` is `0Nf`.

```lisp
(% 10 3)  ; 1
(% -7 2)  ; 1
(% [10 11 12] 3)  ; [1 2 0]
(% 300 0xff)  ; 45
(% 7.5 0x02)  ; 1.5
```

### `(div a b)` — atomic

Floor division: the largest integer not above `a / b`. The result type
comes from the [table above](#result-types), so integers stay integers of
the wider operand's width and a float operand gives a float. A zero divisor
gives null, or `0` for a u8 result, which has no null. Unlike `%`, a u8
divisor alone does not make it `0`: `(div 7 0x00)` is `0Nl`, while
`(% 7 0x00)` is `0`.

```lisp
(div 7 2)  ; 3
(div -7 2)  ; -4
(type (div 7i 2i))  ; 'i32
(div 7.5 2.0)  ; 3.0
```

### `(neg x)` — atomic

Negate a number.

```lisp
(neg 5)  ; -5
(neg [1 -2 3])  ; [-1 2 -3]
```

### `(round x)` — atomic

Round to nearest integer.

```lisp
(round 3.7)  ; 4.0
(round [1.2 2.5 3.8])  ; [1.0 3.0 4.0]
```

### `(floor x)` — atomic

Round down to nearest integer.

```lisp
(floor 3.9)  ; 3.0
```

### `(pow x y)` — atomic

Power. Always returns f64. Vector and query expressions lower to the DAG
executor for morsel-based execution; null in either operand yields `0Nf`.

```lisp
(pow 2 10)  ; 1024.0
(pow [1 2 3] 2)  ; [1.0 4.0 9.0]
```

### `(ceil x)` — atomic

Round up to nearest integer.

```lisp
(ceil 3.1)  ; 4.0
```

### `(abs x)` — atomic

Absolute value.

```lisp
(abs -7)  ; 7
(abs [-3 0 5])  ; [3 0 5]
```

### `(sqrt x)` — atomic

Square root. Always returns f64; negative inputs return `0Nf`.

```lisp
(sqrt 9)  ; 3.0
(sqrt [4 9 16])  ; [2.0 3.0 4.0]
```

### `(log x)` — atomic

Natural logarithm. Always returns f64; non-positive inputs return `0Nf`.

```lisp
(log 2.718281828459045)  ; 1.0
```

### `(exp x)` — atomic

Exponential, `e^x`. Always returns f64.

```lisp
(exp 1)  ; 2.718...
```

### `(sin x)` / `(cos x)` / `(tan x)` — atomic

Trigonometric functions in radians. Always return f64.

```lisp
(sin 0.0)  ; 0.0
(cos 0.0)  ; 1.0
(sin [0.0 1.57079632679])  ; [0.0 1.0]
```

### `(asin x)` / `(acos x)` / `(atan x)` — atomic

Inverse trigonometric functions in radians. `asin` and `acos` return `0Nf` for values outside `[-1, 1]`.

```lisp
(asin 1.0)  ; 1.570...
(acos 1.0)  ; 0.0
(nil? (asin 2.0))  ; true
```

### `(reciprocal x)` — atomic

Reciprocal, `1/x`. Always returns f64; zero returns `0Nf`.

```lisp
(reciprocal 4)  ; 0.25
(reciprocal [2 0 4])  ; [0.5 0Nf 0.25]
```

### `(signum x)` — atomic

Return the sign as i64: `-1`, `0`, or `1`. Null input stays null.

```lisp
(signum -3.5)  ; -1
(signum [-2.5 0.0 4.0])  ; [-1 0 1]
```

The direct numeric unary functions accept `BOOL`, `U8`, `I16`, `I32`, `I64`, and `F64` inputs. They do not treat temporal encodings as numbers.

## Comparison

All comparison operations are atomic and return boolean values (or boolean vectors).

The operand types must be comparable; any other pair is a `type` error:

- numbers (`BOOL`, `U8`, `I16`, `I32`, `I64`, `F32`, `F64`) with each other
  and with `TIMESPAN`;
- `DATE`, `TIME` and `TIMESTAMP` with each other: two of one type by their
  stored values (every two dates have an exact order, also past the
  timestamp range), two of different types by the instants they hold,
  exactly (a date past the timestamp range orders past every timestamp);
  `TIME` and `TIMESTAMP` also with `TIMESPAN`;
- `GUID`, `SYM` and `STR` each with its own type.

A temporal value is not a number: `(> 2024.01.02 8000)` is a `type` error
rather than a comparison of the stored day count, and so is ordering a
symbol against a number. `==` and `!=` against a null answer without
looking at the other type: `(== 2024.01.02 0N)` is `false`.

The same rule holds inside a query, with the same errors. The one difference
is a string, which a query reads as a symbol, so `(== sym "AAPL")`
compares a `SYM` column with the symbol `AAPL`. This holds for every
comparison (`==` `!=` `<` `<=` `>` `>=`, and `within`, their pair) and
for every string atom, written or computed while the query runs, against
any `SYM` value, whether the planner runs the comparison or the evaluator
does (a mapped column, a lambda's result, an output, `by:`, `update`).
`==` and `!=` look the string up in the value's own symbols: a string no
symbol spells matches nothing, and `""` is the null symbol. `<` `<=` `>`
`>=` order a symbol by its text against the string's bytes, the order of
`asc` on symbols, so `(>= sym "c")` keeps `kiwi` and `zoo` but not `Kiwi`.
Nothing is interned: a string that is not yet a symbol stays one. A string
vector, or a string column, against a symbol is still a `type` error, as
outside a query, however the column is read: by name, quoted (`'c`), or by a
helper the query calls, inlined or called per row. A list of strings is compared cell by cell, each string as
the symbol it spells, as a list of symbols would be, on both routes; a cell
that is not a string compares as itself (a number is a `type` error), and
outside a query a list of strings against a symbol stays a `type` error. `min` and `max` of a symbol and a string stay a `type`
error too. `in` reads a set of strings the same way: `(in sym (list "AAPL" "MSFT"))` and
`(in sym ["AAPL" "MSFT"])` keep the rows holding either symbol. Each string
is looked up in the column's own symbols, so a string no row holds matches
nothing, and `""` selects the null rows, as `(== sym "")` does. A set
computed while the query runs reads the same way as a written one. A `GUID`
column against a string is a `type` error, for `==` and for `in` alike.

The reverse is not converted. A `STR` value (a string column, or an `if` over
string literals, see [control flow](control-flow.md)) against a symbol is a
`type` error for `==`, but `in` against a set of symbols answers `false` for
every cell, with no error: `(in s ['a])` over a string column `s` keeps no
row. Write the set as strings, `(in s ["a"])`, or convert the column,
`(in (as 'SYM s) ['a])`.

### `(== a b)` — atomic

Equal. Works on all types including strings and symbols.

```lisp
(== 3 3)  ; true
(== [1 2 3] 2)  ; [false true false]
```

Dictionaries retain their keys and compare values by key. When keys differ,
the result contains the left keys followed by new right keys; a key present
on only one side compares `false`. An atom broadcasts over dictionary values.
Tables compare cell by cell, returning boolean columns. Table column names
and order and row counts must agree, otherwise `==` raises `length`. An atom
broadcasts over all cells. Other comparisons and arithmetic keep their
existing behavior. In particular, `!=` still rejects dictionaries and tables.
Nonempty dictionary key vector types must match; different key types raise `type`.
Identical key vectors compare values positionally; otherwise each left value
compares with the right value for its key. For example, `[a b]` versus
`[a c]` with values `[1 2]` on both sides yields `{a:true b:false c:false}`.
A dictionary holds each key once, so none is repeated on either side.
Keyed-table comparisons support single and composite keys, including durations.

### `(identical a b)`

Returns one boolean for whole-value identity: the same type, shape and
contents recursively. Numeric types are never promoted. Type and length
mismatches return `false`. Lists and typed vectors are distinct types.
Nulls match only the same type; floating values compare exactly, with NaNs
matching NaNs and negative zero matching positive zero. Strings compare by
bytes and symbols by text. Storage attributes and indexes do not matter.
Dictionary keys and values must agree in order; tables must have the same
column names in order and identical columns. Lazy values are evaluated.
Builtins match the same builtin; lambdas match only the same function object.

```clojure
(identical [1 2] [1 2])  ; true
(identical 1 1i)        ; false
(identical (list 1 2) [1 2]) ; false
(== {a: 1 b: 2} 1)     ; {a:true b:false}
```

### `(!= a b)` — atomic

Not equal.

```lisp
(!= 3 4)  ; true
```

### `(< a b)` — atomic

Less than.

```lisp
(< 3 5)  ; true
(< [1 5 3] 4)  ; [true false true]
```

### `(<= a b)` — atomic

Less than or equal.

```lisp
(<= 3 3)  ; true
```

### `(> a b)` — atomic

Greater than.

```lisp
(> 5 3)  ; true
```

### `(>= a b)` — atomic

Greater than or equal.

```lisp
(>= 5 5)  ; true
```

### `(within x [lo hi])`

Check whether each element of `x` (or `x` itself, an atom) lies in the inclusive range `[lo hi]`. The range is a two-element vector or list. `within` is `(and (>= x lo) (<= x hi))`, in a query and outside one. So it accepts every pair of types `>=` and `<=` accept and answers as they do:

- mixed widths, and an integer against a float;
- a `DATE` against a `TIMESTAMP` range, and a `TIMESPAN`;
- a null ranks below every value;
- a reversed range (`lo` above `hi`) holds nothing.

A pair the comparisons reject, such as a `DATE` against an integer range, raises their `type` error.

```lisp
(within [1 5 9] [3 7])  ; [false true false]
(within [1 2 3] [2h 3h])  ; [false true true]
(within 2.5 [2 3])  ; true
(within [2026.01.05 2026.01.06] [2026.01.06D00:00:00.000 2026.01.07D00:00:00.000])  ; [false true]
```

## Logic

### `(and a b)` — atomic

Logical AND. On atoms it answers one boolean; on a vector or a list it
works element by element, each element by its truthiness, and returns a
boolean vector (a nested list keeps its shape). An atom broadcasts, and two
collections of different lengths are a `length` error. The exception is a
first operand that is an atom and already decides the answer: it is
returned without reading the rest, as one boolean: `(and false [1 0 2])` is `false`, `(or true [1 0])`
is `true`. Inside a query the answer is per row either way.

```lisp
(set x 5)
(and (> x 0) (< x 10))
(and [true false] (list true true))  ; [true false]
(and [1 0 2] true)                   ; [true false true]
```

The truth value of an element: `false`, zero, null and NaN are false; any
other number or temporal is true, and so is any symbol, string or GUID that
is not null. A query reads its operands the same way, so
`(select {from: t where: (and qty (> price 100))})` keeps the rows where
`qty` is non-zero and not null.

An explicit cast to BOOL/B8 follows the same rule: `(as 'B8 x)` turns a
numeric or temporal null into `false`, so `(not 0Ni)` and
`(not (as 'B8 0Ni))` are both `true`, and `(where (as 'B8 [0Ni 1i]))` is
`[1]`. Up to 3.6.0 the cast gave `true` instead; see
[Null Semantics in Casting](../guides/types.md#null-semantics).

### `(or a b)` — atomic

Logical OR, element by element on collections, as `and` is.

```lisp
(set x 5)
(or (== x 0) (== x 10))
```

### `(not x)` — atomic

Logical NOT. Flips boolean values. A STR, SYM or GUID vector is a `type`
error: `not` has no meaning for those cells.

```lisp
(not true)  ; false
(not [true false true])  ; [false true false]
(not (list 1 0))         ; [false true]
```

Comparisons (`==`, `!=`, `<`, `<=`, `>`, `>=`) on a list also give a
boolean vector, element by element, as on a typed vector.

## Aggregation

Aggregation functions reduce a vector to a single scalar. They carry the `FN_AGGR` flag and are recognized by the `select`/`update` query planner for group-by operations.

A `LIST` whose cells are all atoms of one temporal type (DATE, TIME,
TIMESTAMP or TIMESPAN) is reduced by `min`, `max`, `avg`, `med`, `dev`,
`stddev`, `var`, `var_pop`, `sum`, `quantile`, `percentile`, `top`
and `bot` as the vector of those cells is, with the same value, type and
nulls: `(max (list 2026.01.01 2026.01.02))` is `2026.01.02`, as
`(max (concat 2026.01.01 2026.01.02))` is. `top` and `bot` take a `LIST` of
atoms of one numeric type the same way: `(top (list 1i 3i) 1)` is the I32
vector `[3]`, as `(top (concat 1i 3i) 1)` is; on a `LIST` of mixed cells
they stay a `type` error. One exception keeps another type: `med`,
`quantile` and `percentile` of a `LIST` of TIMESPAN nulls only answer `0Nf`,
where the vector answers `0Nn` ([#2016](https://github.com/RayforceDB/rayforce/issues/2016)). Where the
vector form is a `type` error (`sum` of DATEs, `prod`, `all`, `any`), or the
cells have more than one type (`(max (list 2026.01.01 2026.01.02D00:00:00.000000000))`,
`(max (list 2026.01.01 1))`), the list is the `type` error it was.

### `(sum x)` — aggregate

Sum of all elements.

```lisp
(sum [1 2 3 4])  ; 10
```

In a query, the sum of a column plus a constant may be computed from the
column's total; see [A column plus a constant in a query](#affine-sum-avg)
for how an F64 answer can differ from the row-by-row one.

### `(prod x)` — aggregate

Product of all non-null numeric elements. An empty input is the empty product, `1`, and so is a query `prod` over a `where:` that keeps no row.

```lisp
(prod [2 3 4])  ; 24
(prod (as 'I64 []))  ; 1
```

### `(all x)` — aggregate

Returns `true` when every non-null numeric element is truthy. Empty and all-null inputs return `true`.

```lisp
(all [1 2 3])  ; true
(all [1 0 3])  ; false
```

### `(any x)` — aggregate

Returns `true` when at least one non-null numeric element is truthy. Empty and all-null inputs return `false`.

```lisp
(any [0 0 3])  ; true
(any [0 0 0])  ; false
```

### `(count x)` — aggregate

Number of elements. Counts total vector length, including nulls.

```lisp
(count [1 2 3])  ; 3
```

### `(avg x)` — aggregate

Arithmetic mean. The mean of a TIMESPAN vector is a TIMESPAN, rounded to the
nanosecond (half away from zero); `avgs` and `mavg` of a TIMESPAN vector
are TIMESPAN vectors as well. The mean of a vector is computed from an exact
128-bit total, so it is exact to the nanosecond; the grouped, scan and moving
forms go through F64 and are exact up to 2^53 nanoseconds (about 104 days).

A TIMESPAN vector is also accepted by `sums`, `mins`, `maxs`, `msum`, `mmin`,
`mmax`, `avgs`, `mavg`, `mdev` and `deltas`, and answers a TIMESPAN;
`ratios` accepts it and answers F64.

```lisp
(avg [2 4 6])  ; 4.0
```

#### A column plus a constant in a query { #affine-sum-avg }

In a `select` or `update`, `sum` and `avg` of a column plus or minus a
constant, `(+ x c)`, `(+ c x)` or `(- x c)`, may be computed from the
column's own total: the query sums `x` once and adds `n * c` (or, for
`avg`, `c`) at the end, without forming the `n` rows of `x + c`. The answer
can differ from summing the rows `x + c` one by one.

For an I64 or other integer column with an integer constant the result is
exact: the total of `x` and the term `n * c` are added in 128 bits and
divided once, so the query answers what `sum` and `avg` answer over the
materialized rows, on every route (with `where:`, beside other aggregates,
grouped, and on parted tables).

For an F64 column the result is not bit-identical to the row-by-row one.
Each row `x + c` rounds on its own and the query skips that rounding; the
two routes also add in different orders, and `avg` divides at a different
point. Two rows show it:

```lisp
(set t (table [x] (list [9007199254740992.0 -9007199254740992.0])))
(select {from: t s: (sum (+ x 1.0)) a: (avg (+ x 1.0))})
; s 2.0, a 1.0: (2^53 + 1) + (-2^53 + 1) without row rounding
(sum (do (+ (at t 'x) 1.0)))
; 1.0: the row 2^53 + 1 rounds to 2^53 first
```

The bound below holds under two conditions: the rows counted are the `n`
non-null values of `x` (null rows are skipped by both routes), and no
intermediate overflows, that is, every row `x + c`, the product `n * c`, and
every partial total that either route forms in its order of addition stays
finite. A sufficient check for the second condition is
`sum |x| + n * |c| <= 2^1023` (about `8.99e307`). With `T = sum |x| + n * |c|`:

- the two sums differ by at most `(n + 1) * 2^-51 * T`;
- the two averages differ by at most `(n + 1) * 2^-51 * T / n + 2^-1074`.

The sum bound holds for subnormal values as well, because an F64 addition
whose result is subnormal is exact. Each route's division by `n` can
underflow, though, and an underflowing division loses up to half of the
smallest subnormal `2^-1074`, which a relative bound does not cover; the
term `2^-1074` in the average bound accounts for those two divisions. Two
subnormal rows show it:

```lisp
(set t (table [x] (list [5e-324 0.0])))
(select {from: t a: (avg (+ x 5e-324))})
; 5e-324 (2^-1074): the mean of x, 2^-1075, rounds to 0.0 before c is added
(avg (do (+ (at t 'x) 5e-324)))
; 1e-323 (2 * 2^-1074): the rows sum exactly to 3 * 2^-1074, and half
; of that rounds to 2 * 2^-1074
```

When an intermediate overflows, no bound is guaranteed. An overflowing F64
total is `0Nf`, and each route answers `0Nf` or a finite value depending on
whether one of its own partial totals overflowed, which depends on the
values, the constant and the order of the additions; how far the exact
total lies from the F64 limit does not decide it. With rows
`1.7976931348623157e308`, `2^970` and `-1.7976931348623157e308` and
`c = -2^969`, the exact total is `-2^969`: in the query's column total
`1.7976931348623157e308 + 2^970` overflows and the query answers `0Nf`, while the rows `x + c`
cancel and sum to `0.0`.

The query computes from the column total only while `|c|` is below
`2^970`; a larger constant is added row by row, so the answer is the
row-by-row one, and `(sum (+ x -1e308))` over rows `1e308` is `0.0`.

### `(min x)` — aggregate

Minimum value. With two arguments, `(min a b)` is the element-wise minimum,
typed by the [promotion table](#result-types).

```lisp
(min [5 1 9])  ; 1
(min [5 1 9] [2 2 2])  ; [2 1 2]
```

### `(max x)` — aggregate

Maximum value. With two arguments, `(max a b)` is the element-wise maximum,
typed by the [promotion table](#result-types).

```lisp
(max [5 1 9])  ; 9
(max [5 1 9] [2 2 2])  ; [5 2 9]
```

### `(med x)` — aggregate

Median value.

```lisp
(med [1 3 5 7 9])  ; 5.0
```

For a float vector, a midpoint or an interpolation that overflows, as in
`(med [1e308 1e308])` or `(quantile [-1e308 1e308] 0.5)`, is the null `0Nf`,
in a direct call and in a `select`, with or without `by:`, alike.

For a TIMESPAN vector, the median is a TIMESPAN: a median of durations is a
duration. An even-sized input takes the midpoint of the two middle values,
rounded to the nanosecond (half away from zero); an odd-sized input answers one
of its values. `SELECT` uses the same result type, as do `quantile` and
`percentile`. The endpoints are taken from the integer values, so a median
or quantile of a vector is exact at any magnitude.

```lisp
(med [0D01:00:00 0D02:00:00])  ; 0D01:30:00.000000000
```

### `(dev x)` — aggregate

Population standard deviation. The standard deviation of a TIMESPAN vector
(`dev`, `stddev`, `mdev`) is a TIMESPAN, rounded to the
nanosecond; a variance of durations is a squared duration and stays F64.

```lisp
(dev [2 4 4 4 5 5 7 9])  ; 2.0
```

### `(stddev x)` — aggregate

Sample standard deviation.

```lisp
(stddev [1 2 3])  ; 1.0
```

### `(var x)` / `(var_pop x)` — aggregate

Sample and population variance.

```lisp
(var [1 2 3])      ; 1.0
(var_pop [1 2 3])  ; 0.666...
```

#### Variance and standard deviation accuracy

`var`, `var_pop`, `stddev` and `dev` give the same
value, to the bound below, on every route a query takes: keyless or
grouped, `select` or `update`, in-memory, splayed or partitioned, any key
type, any number of workers. Each sums the differences of the values from a
value of the data (the first value of the group, or of the part of it one
worker or one partition summed) and the squares of those differences; an
integer's difference is taken exactly in 64-bit integer arithmetic and
rounded once. The parts combine exactly: each re-centres its sums on the
others' value, and a partition hands its value, its mean about it and its
variance to the merge. So the error
follows the spread of the data, not its magnitude: values near 1e8 or at
timestamp scale (1e18 nanoseconds) are as accurate as values near 1.

For n values, the relative error of the variance is at most
c·n·ε·(1 + z0²), with ε = 2⁻⁵³ ≈ 1.1e-16, c a small constant, and z0 the
largest distance, in standard deviations, between the mean and a value
the sums were taken about. A standard deviation's relative error is half
that. The eager builtin on a vector (`(var v)` outside a query) takes two
passes over the differences from the first value and is tighter: at most
c·n·ε, whatever the data's first value is.

z0 is a few at most when the data does not start far out in its own tail:
for values in no particular order the values summed about are typical
ones, and for values sorted by size the farthest is the minimum or the
maximum (under 2 standard deviations for evenly spread values, about 5 for
a million normally distributed ones). z0 is large when data starts far
from its mean, for example a group whose first value is an outlier a
thousand standard deviations from the rest: the error then grows with
z0², a million-fold in that example, and stays within the bound. That is
the one kind of data where the result can be less accurate than summing
the raw squares, which was accurate for values near 0 and lost everything
once their magnitude was large next to their spread (1e8 + [0 1 2 3] gave
0). A variance of values that are all equal is exactly 0.

Overflow. The sums are doubles; Rayfall has no infinity, and an
overflowing float is `0Nf`, as in `(* 1e300 1e300)`. When an intermediate
of the variance (a difference, the sum of differences or its square, the
sum of squares) overflows, every member of the family returns `0Nf`,
standard deviations included, never a wrong number. Only a tiny negative
residue from rounding is taken as 0. The sum of differences is the one to
watch: it is about n·|x − first value|, and its square overflows once that
passes roughly 1e154. For example, a million values alternating 0 and 1e149
sum to about 5e154: a grouped `(var_pop v)` over them gives `0Nf`, while
the eager builtin (two passes, the second about the mean) and, here, the
keyless routes (whose partial sums per chunk stay smaller) give the
variance 2.5e297. Squares that overflow outright overflow on
every route: `(stddev [1e300 -1e300 1e300])` is `0Nf`. Routes may differ
in whether they overflow, since each takes its sums about a different value
(the first of the group, of a worker's part or of a partition). Ordinary
data is far from these magnitudes and is unaffected.

### `(pearson_corr x y)` — aggregate

Pearson correlation over paired non-null numeric inputs. A side with no
spread (a constant column, or fewer than two pairs) gives `0Nf`, and so
does a side whose sum of squared differences from its mean is below 2^-1000
(about 9e-302) or overflows; see
[Covariance and correlation accuracy](#covariance-and-correlation-accuracy).

```lisp
(pearson_corr [1 2 3] [2 4 6])  ; 1.0
```

### `(cov x y)` / `(scov x y)` — aggregate

Population and sample covariance over paired non-null numeric inputs.

```lisp
(cov [1 3] [2 6])   ; 2.0
(scov [1 3] [2 6])  ; 4.0
```

#### Covariance and correlation accuracy

`cov`, `scov` and `pearson_corr` sum the differences of the pairs from a
pivot pair, and their products (and, for `pearson_corr`, their squares):
- the pivot starts at the first pair of each part a route sums (a group,
  the part of it one worker or one partition sums);
- at every power of two from 8 pairs, it moves to the running mean, and
  the sums are re-expressed about it exactly;
- parts combine exactly: the smaller part is re-expressed about the larger
  part's pivot, which lies within about a standard deviation of the
  combined mean.

After the move at the largest power of two up to the count, the pivot is
the mean of at least half the pairs, so it lies within about a standard
deviation of the final mean whatever the order of the rows. Below 8 pairs
the pivot is the first pair: one pair at distance d from the mean of m
pairs makes their variance at least d²/m, so the correction it leaves is
at most m < 8 times the spread's rounding, inside the bound below.

For values whose magnitudes are all below 1e150, the error is that of
rounding sums of n pairs, whatever the order of the rows, on every route,
at any worker count and any partition split. For `cov` and `scov` it is
at most about 3·n·u times the pairs' spread, sqrt(var x · var y), where
u = 2^-53 ≈ 1.1e-16 is the double's unit roundoff: the sum of products
adds n terms that each round, and with the pivot within a standard
deviation of the mean their sizes add up to at most about 2n times the
spread. So `cov` is within 1e-9 of the spread for groups of up to 3
million pairs, and within 3.3e-8 at 100 million. `pearson_corr` combines
that sum with the two sums of squares: its error is at most about 6·n·u,
within 1e-9 for groups of up to 1.5 million pairs. The bounds are worst
cases: rounding errors mostly cancel, and typical errors grow like the
square root of n. Different worker counts and splits add the parts in a
different order, so their answers can differ from each other, within the
same bounds.

Large values close together are as accurate as small ones: values near
1e8 or 1e15, or 3e38 in F32, give the covariance and correlation of their
spread, and outliers among them, first, last or anywhere, do not leave
cancellation behind.

Two cases hold exactly:
- a column whose values are all equal, of any type, has a covariance of
  exactly 0 and a correlation of `0Nf`;
- the covariance of `1e8 + [0 1 2 3]` with itself is its population
  variance, 1.25.

Integers. When both sides of a pair are integers or temporals, each
side's pivot is an integer: the first value exactly, then the mean rounded
to an integer, anywhere in the int64 range. The differences are taken in
integer arithmetic, with one rounding to a double, so integer data keeps
integer-valued sums. Beside a float side, a 64-bit integer side (I64,
TIMESTAMP, TIMESPAN) keeps that integer arithmetic. A narrower integer
side (I32, I16, U8, BOOL, DATE, TIME) takes the float side's arithmetic:
its values and their differences are exact as doubles. A float side takes
its differences in doubles. So the covariance of
`10000000000000000 + [0 1 2 3]` with `[0 1 2 3]` is 1.25, with the second
side integer or float, and a column of 9223372036854775807 has a
covariance of 0.

The final correction is formed so that no intermediate passes the largest
double where the sums themselves do not: a covariance whose sums fit is
never `0Nf` from the correction alone. The sums hold about n·cov, so they
must fit the double range themselves.

Limits, at both ends of the double range:
- **Values from 1e150.** A difference, a product or the final correction
  can overflow or cancel, so for such magnitudes the answer may be `0Nf` or
  inaccurate, as the raw formula's was.
- **Spreads below about 1e-150.** The products and squares of the
  differences underflow into subnormals or to zero, so `cov` and `scov`
  may be `0Nf` or inaccurate. `pearson_corr` is `0Nf` when a side's sum of
  squared differences from its mean is below 2^-1000, about 9e-302, or is
  not finite: below that, the rounding of subnormal squares can reach the
  leading digits (x²/3 for x = 2^-537 rounds to 0). Above it, that rounding
  adds less than a millionth of the bound above. So
  `(pearson_corr [0.0 1e-160 2e-160] [0.0 1e-160 3e-160])` is `0Nf`, and
  `[0 0 1]` times 2^-537 against `[0 1 0]` is `0Nf` up to 2^-500 and -0.5
  from 2^-499.

Neither range carries a guarantee.

```lisp
(cov (take 3e38e 200000) (take 3e38e 200000))   ; 0.0
(cov (+ 1e8 [0 1 2 3]) (- 7 (* 2 (+ 1e8 [0 1 2 3]))))   ; -2.5
(cov [10000000000000000 10000000000000001 10000000000000002 10000000000000003] [0 1 2 3])   ; 1.25
(pearson_corr (+ 1e8 [0 1 2 3]) (- 7 (* 2 (+ 1e8 [0 1 2 3]))))   ; -1.0
```

### `(wsum weights values)` / `(wavg weights values)` — aggregate

Weighted sum and weighted average over paired non-null inputs. `wavg` returns null when there are no valid pairs or the total weight is zero.

```lisp
(wsum [1 3] [10 20])  ; 70.0
(wavg [1 3] [10 20])  ; 17.5
```

Unary numeric reducers skip nulls where applicable. Binary reducers skip a row when either input is null. Inside `select`/`by:`, aggregate reducers lower to morsel-based DAG paths that can run in parallel and poll for cancellation.

### `(first x)` — aggregate

First element of a vector. A direct call is positional: it returns the
element at the front, a null included, for every type. In a query, inside
`select … by:` or as the aggregate of a keyless `select` output, `first` is
an aggregate and skips nulls like the other aggregates, so it returns the
first non-null cell, or the null when every cell is null. See
[Nulls in a query](#first-last-nulls) below.

```lisp
(first [10 20 30])  ; 10
(first [0Nl 1])     ; 0Nl
(first ["" "x"])    ; ""   the STR null, by position
```

### `(last x)` — aggregate

Last element of a vector, with the same split as `first`: positional in a
direct call, the last non-null cell in a query.

```lisp
(last [10 20 30])  ; 30
(last [1 2 0Nl])   ; 0Nl
(last ["x" ""])    ; ""
```

#### Nulls in a query { #first-last-nulls }

The empty string is the STR null, as `'` is the SYM null and `0Nl` the I64
one, so a grouped or keyless-select `first` or `last` skips `""` cells the way
it skips `0Nl`:

```lisp
(set t (table [g s] (list ['a 'a 'b 'b] ["x" "" "y" ""])))
(at (select {from: t by: g l: (last s)}) 'l)   ; ["x" "y"]   "" skipped
(at (select {from: t l: (last s)}) 'l)         ; ["y"]
(last ["x" ""])                                ; ""          positional
```

The two forms answer different questions. A direct `(last v)` is an
accessor, the same as `(at v (- (count v) 1))`, so it returns whatever sits
there. In a query, `first` and `last` are aggregates like `sum`, `min` and
`max`, which all skip nulls, so a group's `last` is its last known value. A
group whose cells are all `""` gives `""`. To get the positional answer in
a `by:` select, index the group instead: `(at s (- (count s) 1))` gives
`["" ""]` above.

The skip applies wherever `first` or `last` aggregates a group's rows,
including inside the body of a helper called from a query, for a value of
the query's rows: `(fn [x] (let q 1) (first x))` applied to a column gives
the first non-null cell, as `(first h)` does
([#1673](https://github.com/RayforceDB/rayforce/issues/1673)).
Which arguments a query reads as rows is set out in
[Aggregate sources](../queries/select.md#aggregate-sources).

### `(distinct x)` — aggregate

Unique elements of a vector or list, in the order values first appear. A list
keeps each cell where it first occurs, whether its cells are atoms, vectors or
nested lists. A string atom gives its characters, in the order they first
appear: `(distinct "tset")` is `"tse"`.

List cells are equal when their values are, the rule `distinct`,
`except`, `sect`, `union`, `group`, `xkey` and keyed-table `==` share: a
vector cell equals one of the same type, length and elements, and in F64
and F32 vector cells, as between float atoms, negative zero equals positive
zero. NaN, the F64 null, equals NaN and no number.

```lisp
(distinct [3 1 3 2 1])          ; [3 1 2], in the order values first appear
(distinct (list [1] [2] 3 [1])) ; [[1] [2] 3]
(count (distinct (list [0.0] (enlist (neg 0.0))))) ; 1
```

## Ordering

Sorting and ranking operations for vectors and tables.

### `(asc x)`

Sort a vector in ascending order. One value, an atom, is itself; in a
query output it answers as that value written alone, under `by:` each
group's own
([whole-column projections](../queries/select.md#whole-column-projections)).

```lisp
(asc [3 1 2])  ; [1 2 3]
(asc 5)        ; 5
```

### `(desc x)`

Sort a vector in descending order. One value, an atom, is itself, in a
query output too, as for `asc`.

```lisp
(desc [3 1 2])  ; [3 2 1]
(desc 5)        ; 5
```

### `(iasc x)`

Return indices that would sort the vector ascending (grade up).

```lisp
(iasc [30 10 20])  ; [1 2 0]
```

### `(idesc x)`

Return indices that would sort the vector descending (grade down).

```lisp
(idesc [30 10 20])  ; [0 2 1]
```

### `(xasc table col)`

Sort a table ascending by the named column. A parted table is sorted across
all of its partitions into an in-memory table, the partition-key column
included; see [Loading Partitioned Data](../storage/index.md#loading-partitioned-data).

```lisp
(set trades (table [sym price] (list [AAPL GOOG AAPL] [150.0 280.0 151.0])))
(xasc trades 'price)
```

### `(xdesc table col)`

Sort a table descending by the named column. A parted table is sorted as
`xasc` sorts one.

```lisp
(xdesc trades 'price)
```

### `(xrank n x)`

Assign each element to one of `n` equal-sized buckets (quantile rank).

```lisp
(xrank 4 [10 20 30 40 50 60 70 80])  ; [0 0 1 1 2 2 3 3]
```

## Generation

Functions for creating, reshaping, and searching vectors.

### `(til n)`

Generate integers from 0 to n-1.

```lisp
(til 5)  ; [0 1 2 3 4]
```

### `(take x n)`

Take the first `n` elements from a vector, or repeat/cycle `x` to length `n`.

```lisp
(take [10 20 30 40] 3)  ; [10 20 30]
(take [A B] 5)  ; [A B A B A]
```

### `(reverse x)`

Reverse a vector, a table's rows, or a dictionary's entries. A table keeps
its column names and types; a dictionary's keys and values move together.
One value, an atom, is itself: in a query output `(reverse 5)` is `5` in
every row and `(reverse (sum v))` is `(sum v)`
([#2117](https://github.com/RayforceDB/rayforce/issues/2117)), under
`by:` each group's own
([#2150](https://github.com/RayforceDB/rayforce/issues/2150)).

```lisp
(reverse [1 2 3])  ; [3 2 1]
(set t (table [a b] (list [1 2 3] ["x" "y" "z"])))
(at (reverse t) 'a)  ; [3 2 1]
(reverse (dict ['a 'b 'c] [10 20 30]))  ; {c:30 b:20 a:10}
(reverse 5)  ; 5
```

### `(where x)`

Return indices where the boolean vector is true.

```lisp
(where [false true false true])  ; [1 3]
(where (> [10 5 20] 8))  ; [0 2]
```

### `(find x val)`

Find the index of the first occurrence of `val` in vector `x`.

```lisp
(find [10 20 30] 20)  ; 1
```

### `(xbar x n)`

Round each element down to the nearest multiple of `n` (bucketing).
A temporal `x` keeps its type. A null `x`, atom or element, gives the null of
the result type. `xbar` takes a number (B8, U8, I16, I32, I64, F32, F64)
bucketed by a number, and a DATE, TIME or TIMESTAMP `x` bucketed by an
integer or by a temporal value; any other pair, such as a symbol or a date
bucket on a number, is a `type` error (`xbar: unsupported operand types, got
i64 and date`), in a query as outside one. A float bucket (F32 or F64) on a
DATE, TIME or TIMESTAMP `x` is a `type` error too; an empty `x` still gives
an empty result, with no error.

```lisp
(xbar [3 7 12 18] 5)       ; [0 5 10 15]
(xbar [2000.01.10 0Nd] 7)  ; [2000.01.08 0Nd]
(xbar 0Nd 7)               ; 0Nd
```

## Higher-order Functions

Functions that take other functions as arguments for flexible iteration patterns.
Inside a query, a helper they call sees the source columns its body reads, as a
direct call of the helper does, however the helper was reached
([Names in queries](name-resolution.md#names-in-queries)).

### `(map f x)`

Apply function `f` to each element of `x`. Results that are atoms of the
same type form a typed vector; anything else forms a list.

```lisp
(map (fn [x] (* x x)) [1 2 3])  ; [1 4 9]
```

When `f` is a one-parameter function whose body is one expression built from
its parameter, atom literals and the element-wise operators (`+ - * / % div`,
the comparisons, `neg abs round floor ceil sqrt log exp pow fill`), and `x` is
a numeric, temporal or boolean vector of at least 10 elements, `f` runs once
per chunk of 65,536 elements instead of once per element. The result is the
one the per-element calls give, nulls and errors included, and a cancel is
checked before each chunk, at the elements the per-element calls check it.

### `(map f val x)`

The three-argument form holds one operand fixed: it calls `f(val, elem)` for
each element of `x`, passing `val` whole every time. A collection `val` gives
one row per element, as `map-right` does. Results are collected as in
`(map f x)`.

```lisp
(map + 100 [1 2 3])                  ; [101 102 103]
(map + [1 2 3] [10 20])              ; [[11 12 13] [21 22 23]]
```

`map` takes exactly 2 or 3 arguments and raises `domain` otherwise; the
extra arguments are not ignored.

In a query evaluated row by row, `f` gets the element a column's cell
as `x` stands for, so the answer is the one outside the query with the
columns as values: `(select {r: (map str-find "x" c) from: t})` answers
as `(map str-find "x" C)` does, and `(map-left str-find s c)` raises as
`(map-left str-find S C)` does, the held column being a vector pattern.
`val` held fixed stays the column, and so does the column's own name in
`f`'s body. An element of a string column is still that column's value:
compared with a symbol it is the `type` error, as `(== s c)` is in the
query. `pmap`, `map-left` and `map-right` do the same
([#2031](https://github.com/RayforceDB/rayforce/issues/2031)).

### `(fold f init x)`

Left fold. Accumulate over `x` starting from `init` using binary function `f`.

```lisp
(fold + 0 [1 2 3 4])  ; 10
```

### `(scan f x)`

Running fold (prefix scan). Returns a vector of intermediate accumulation results.
For I16, I32 and I64 vectors, `scan +` and `scan *` wrap at the input width.
If a prefix reaches the null sentinel, that prefix and all following ones are null.

```lisp
(scan + [1 2 3 4])  ; [1 3 6 10]
(scan * [1 2 3 4])  ; [1 2 6 24]
```

For common time-series scans, prefer the built-in DAG forms. They avoid per-row function calls, run through morsel-based kernels, and can be used directly inside `select` projections:

```lisp
(sums [1 2 3 4])            ; [1 3 6 10]
(prds [1 2 3 4])            ; [1 2 6 24]
(avgs [2 4 6])              ; [2.0 3.0 4.0]
(mins [3 1 2])              ; [3 1 1]
(maxs [3 1 2])              ; [3 3 3]
(fills (as 'I64 (list 0N 2 0N))) ; [0Nl 2 2]
(fills (table [t value]
              (list [1 2 3] (as 'I64 (list 10 0N 30))))) ; fills each column
(differ [1 1 2 2])          ; [true false true false]
(msum 3 [1 2 3 4])          ; [1 3 6 9]
(mavg 3 [1 2 3 4])          ; [1.0 1.5 2.0 3.0]
(mmin 3 [3 2 4 1])          ; [3 2 2 1]
(mmax 3 [3 2 4 1])          ; [3 3 4 4]
(mcount 3 [1 2 3 4])        ; [1 2 3 3]
(mvar 2 [1 3 5])            ; [0.0 1.0 1.0]
(mdev 2 [1 3 5])            ; [0.0 1.0 1.0]
```

The moving forms take a positive integer window first. Constant windows inside query projections lower to DAG operations; dynamic windows still evaluate as ordinary function calls.

On floats, each `msum` and `mavg` result reads only the rows of its own window, so a huge value earlier in the column does not change the windows after it. A window total past the largest F64 is `0Nf`, and a mean is null only when its window holds no values. `avgs` stays finite when the running total itself would overflow:

```lisp
(msum 2 [1e300 1e300 1.0 2.0])  ; [1e300 2e300 1e300 3.0]
(msum 2 [1e308 1e308 1.0 2.0])  ; [1e308 0Nf 1e308 3.0]
(mavg 2 [1e308 1e308 1.0 2.0])  ; [1e308 1e308 5e307 1.5]
(avgs [1e308 1e308 1.0 2.0])    ; [1e308 1e308 6.67e307 5e307]
```

### `(apply f a b)`

Call the binary function `f` on the elements of two collections taken in step:
`f(a_0, b_0)`, `f(a_1, b_1)`, and so on. The result is as long as the shorter
collection, and is collected as `map`'s is (a typed vector while the results are
atoms of one vector type, otherwise a list). Two atoms call `f` once; an atom
beside a collection is a `type` error. It takes exactly three arguments.

```lisp
(apply + 1 2)                      ; 3
(apply + [1 2 3] [10 20 30])       ; [11 22 33]
(apply + [1 2 3 4] [10 20])        ; [11 22]
(apply concat ["a" "b"] ["x" "y"]) ; ["ax" "by"]
```

To hold one operand fixed instead, use `(map f val v)` or `map-right`.

### `(filter vec mask)`

Keep elements of `vec` where the boolean `mask` is true.

```lisp
(filter [1 2 3 4] (> [1 2 3 4] 2))  ; [3 4]
```

### `(pmap f x)`

`map` with its calls run in parallel on the thread pool's workers when that is
safe and worth it. It takes the same forms as `map`: `(pmap f x)` or
`(pmap f val x)`, and `domain` for any other number of arguments. It returns
the value `map` returns, of the same type and in the input's order, and the
error `map` reports.

```lisp
(set B (til 3000))
(set heavy (fn [x] (count (distinct (% (* B 7) (+ 1 (% x 97)))))))
(pmap heavy (til 10000))         ; heavy's calls spread over the workers
(pmap (fn [x] (* x x)) [1 2 3])  ; [1 4 9]: too cheap to dispatch, runs as map
(pmap + 100 [1 2 3])             ; [101 102 103]
```

The calls run on the workers only when the function is proven pure, so the
order the calls run in cannot be seen. The proof judges the functions a call
will reach, not the names written in the body. A builtin is recognized by its
own registered name, whatever names it is bound to now: with `reverse` bound
to `rand`, a call of `reverse` is a call of `rand`. A lambda that was already
compiled is judged by what its compiled code holds and by what its names are
bound to when `pmap` is called: a builtin the compiler kept for a name counts
even after the name is rebound (the code calls the new value then, but the
proof does not tell the two apart), and every name is judged by its binding. The proof is taken at every call,
so a rebinding between two calls is seen. A function is proven pure when it
is:

- A builtin that is deterministic, has no effect, reads nothing but its
  arguments and never calls back into user code: arithmetic and comparisons,
  aggregates (`sum`, `avg`, `min`, `max`, `count`, ...), the string verbs
  (`upper`, `lower`, `trim`, `like`, ...), the collection verbs (`til`, `take`,
  `drop`, `distinct`, `asc`, `in`, `where`, `group`, `at`, ...) and the casts
  the query planner lowers.
- A lambda whose body is built only from such calls, its parameters, its
  captures, `let` locals, literals and global data, with the forms `if`, `do`,
  `let`, `and`, `or` and `quote`.

Anything else runs as `map` does, on the calling thread, in order. That includes
a body that uses `set`, prints, does I/O, calls `rand`, `eval` or a dotted
(`.sys`, `.ipc`, `.db`, ...) builtin, calls a user function, a local or a lambda
literal, or is a trusted (`.sys.trust`) lambda, and a body naming a function
or a value that a `let` in a live frame hides, such as `(do (let k first)
(pmap g xs))` for a `g` that calls `k`: a worker does not see that frame, so
the calls stay where the `let` is seen. It also includes any call
inside a `select`, inside another `pmap`'s calls, under `.sys.profile` or the
query profiler, and on a pool with no workers (`-c 1`).

**Choosing the route.** `pmap` decides between running the rest of the calls on
the workers and running them on the calling thread, as `map` does, from a
timing probe of its first calls. The route therefore depends on time, and the
same input can run sequentially on one call and in parallel on another. The
results, the errors and the effects never differ between the two routes: only a
function proven pure is ever run on the workers.

- An input of fewer than 16 elements runs as `map` outright, with no probe.
- Otherwise the calls start on the calling thread, in `map`'s own loop. The clock
  is read after 1, 2, 4, 8, … calls. The first call is not counted: it pays for
  cold caches and page faults. Each later reading closes a window of calls, and a
  call's cost is the lower of the last two windows' per-call times. One window
  stretched by a stall or a clock jump therefore cannot make cheap calls look
  heavy. A clock that does not move forwards ends the probe, and the calls stay
  on the calling thread.
- After the windows cover about 100 µs, the rest go to the workers only when:
  - one call costs at least about 4 µs;
  - the remaining calls would take at least about 1 ms;
  - the probed calls did not use the thread pool themselves.
- A body that uses the pool itself (one over large vectors, whose kernels already
  run on the workers) stays on the calling thread. Running several such calls at
  once would give up that parallelism, and it would hold several large vectors at
  once instead of one that the caches hold.
- Each worker evaluates its share on a VM of its own, with the caller's `-U`
  restriction. Builtins inside a call that would use the pool run inline on that
  worker. The workers take the calls in chunks of about 50 µs each at the
  probe's estimate.
- The workers time their own calls. Once a worker's last 8 calls average under
  an eighth of the probe's estimate and under about 4 µs, no more calls go to
  the workers, and the rest run on the calling thread as in `map`.

When the probe is right, `pmap` costs at most what `map` costs plus the probe:
a few clock reads, plus the calls made before the decision, which `map` makes
anyway. A probe on the first calls can be wrong when later calls are much
cheaper, for example after a few heavy elements. A cheap call costs more on a
worker than on the calling thread, because the calls share the function's
objects across cores. In that case the workers stop after a few calls each, and
the wrong dispatch costs those calls plus waking the pool. The workers judge by
their own timings, and those include that sharing cost. So a tail that still
measures above the cutoff on the workers keeps running there.

An error at one element stops the workers from starting later elements. The
first element left without a value is then evaluated again on the calling
thread, and the rest follow there in order, as in `map`. So the error you get,
with its source position, is the one `map` gives, from the lowest failing
element. An interrupt also ends as it does in `map`.

## Quick Reference Table

| Category | Functions |
|---|---|
| **Arithmetic** | `+` `-` `*` `/` `%` `div` `neg` `round` `floor` `ceil` `abs` `sqrt` `log` `exp` `sin` `asin` `cos` `acos` `tan` `atan` `reciprocal` `signum` `pow` |
| **Comparison** | `==` `!=` `<` `<=` `>` `>=` `within` |
| **Logic** | `and` `or` `not` |
| **Aggregation** | `sum` `prod` `all` `any` `count` `avg` `min` `max` `med` `dev` `stddev` `var` `pearson_corr` `cov` `scov` `wsum` `wavg` `first` `last` `distinct` |
| **Ordering** | `asc` `desc` `iasc` `idesc` `xasc` `xdesc` `xrank` |
| **Generation** | `til` `take` `reverse` `where` `find` `xbar` |
| **Higher-order** | `map` `fold` `scan` `apply` `filter` `pmap` |

!!! note "Auto-mapping"
    Arithmetic, comparison, and logic functions automatically map over vectors element-wise. You do not need explicit `map` calls for these — `(+ [1 2 3] 10)` works directly.

For equality, mixing a dictionary with a table is a `type` error in either
operand order; a dictionary's keys are not interpreted as table columns.

Table equality and identity read stored columns as values: encoded and
partitioned columns are materialized, including virtual partition columns.
