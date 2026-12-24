# Type Casting & Coercion

!!! note "On this page"

    1. [The `as` Function](#as-function)
    2. [The `type` Function](#type-function)
    3. [Implicit Coercion Rules](#implicit-coercion)
    4. [String ↔ Type Conversions](#string-conversions)
    5. [Null Semantics in Casting](#null-semantics)
    6. [Symbol vs String](#sym-vs-str)
    7. [Date/Time Types](#date-time)
    8. [GUID Type](#guid)
    9. [sym-name Function](#sym-name)
    10. [Practical Examples](#practical-examples)

## 1. The `as` Function { #as-function }

The `as` function performs explicit type conversion. It takes a type symbol and a value, returning the value cast to that type.

```text
(as 'type-symbol value)
```

**Supported type symbols:**

| Symbol | Type | Description |
|---|---|---|
| `'i16` | 16-bit integer | Short integer |
| `'i32` | 32-bit integer | Standard integer |
| `'i64` | 64-bit integer | Long integer (default) |
| `'u8` | unsigned 8-bit | Byte values |
| `'f32` | 32-bit float | Single precision; an f64 past its range saturates to ±3.40e+38 |
| `'f64` | 64-bit float | Double precision (default) |
| `'b8` | Boolean | true / false |
| `'str` | String | Variable-length text |
| `'sym` | Symbol | Dictionary-encoded string |
| `'date` | Date | Days since 2000-01-01 |
| `'time` | Time | Milliseconds since midnight |
| `'timestamp` | Timestamp | Nanoseconds since 2000-01-01T00:00:00 |
| `'timespan` | Duration | Signed count of nanoseconds |
| `'LIST` | Generic list | Boxes a typed vector into a `LIST` of atoms (see [Vector casts](#as-function)) |
| `'guid` | GUID | 16-byte unique identifier |

F32 literals use a trailing lowercase `e`: `42e`, `1.5e`, or `-1.5e`.
Scientific notation keeps its exponent: `1e3` is F64, while `1e3e` is F32.
An F32 vector is written with a suffix on each element, `[1e 2e 0Ne]`, or
with one final suffix that types the whole literal, `[1 2.5 0N 3e]`; `h` and
`i` work the same way for I16 and I32 (`[1 2 3h]`). See
[Typed vector literals](../language/syntax.md#typed-vector-literals).
Finite values beyond the F32 range saturate just as casts do. F32 values
print with the suffix so parsing the output preserves the element type;
the configured display precision still controls decimal rounding.

F64 and F32 values have a null sentinel but no positive or negative infinity
value; an infinity arriving through `de`, IPC or the Parquet reader is read as
the null, and only a splayed or parted column (a LIST column's float cells
included) written by an older build can still hold one (see
[Float infinity compatibility](../storage/index.md#float-infinity-compatibility)).
Non-finite arithmetic results are returned as null (`0Nf`, `0Ne`), so an
overflowed result is treated as missing by null-aware operations such as `fill`
and aggregates, except where a vector kernel does not flag the null it produces:
`(sums [1e308 1e308])` ends in a null that `fill` replaces but `nil?` does not
report, and `avg` and `sum` of it return `0Nf` instead of skipping it (see the
exception in [Floats](../language/syntax.md#floats)).
This differs from systems that retain IEEE infinities as values. An overflowing
F32 result is null just as an F64 one is: `(* 1e38e 10e)` is `0Ne`, and `nil?`
is true for it. Only an explicit `as 'F32` cast or an F32 literal saturates at
the F32 limits.

Casting F32 to STR instead produces plain numeric text without the literal
suffix (for example, `(as 'STR 1.5e)` returns `"1.5"`). It uses nine
significant digits so casting the string back to F32 preserves the value.

**Numeric casts:**

```lisp
; Integer to float
(as 'f64 42)          ; 42.0

; Float to integer (truncates)
(as 'i64 3.14)        ; 3

; Narrow to wide integer
(as 'i16 100)         ; 100i16
```

**Boolean casts:**

```lisp
; Integer to boolean
(as 'b8 1)          ; true
(as 'b8 0)          ; false

; Boolean to integer
(as 'i64 true)        ; 1
(as 'i64 false)       ; 0
```

**String and symbol casts:**

```lisp
; String to symbol
(as 'sym "hello")    ; 'hello

; Symbol to string
(as 'str 'hello)     ; "hello"
```

**Temporal casts from strings:**

```lisp
; Parse date from ISO string
(as 'date "2024.01.15")         ; 2024.01.15

; Parse time from string
(as 'time "12:30:00")           ; 12:30:00.000

; Parse timestamp (ISO 8601 input accepted; display uses the `D` separator)
(as 'timestamp "2024-01-15T12:30:00.000")  ; 2024.01.15D12:30:00.000000000
```

**Vector casts:** for the numeric, string and temporal targets, `as` maps
element-wise over vectors.

`'LIST` is the exception: it is not element-wise. It boxes the whole vector into
a `LIST` of atoms, null cells staying typed null atoms. A `LIST` is returned
unchanged, and an atom, a dict or a table is a `type` error
(`as: cannot cast i64 to list`, `as: cannot cast DICT to list`,
`as: cannot cast TABLE to list`).

```lisp
(as 'LIST [1 2])      ; (1 2), a LIST of two i64 atoms
(as 'LIST 1)          ; type error: as: cannot cast i64 to list
```

In a query `as 'LIST` is a container cast: it reads the whole column, as the
eager cast does, on every route. Element-wise builtins work row by row in a
query; a cast to `LIST` boxes the column instead. With
`T: (table [k v] (list [1 1 2] [10 20 30]))`:

| Query | Evaluation | Result |
|---|---|---|
| `(select {r: (as 'LIST v) from: T})` | whole column | `r` is a `LIST` column of i64 atoms, `(as 'LIST v)` |
| `(select {r: (as 'LIST v) from: T where: (> v 15)})` | whole column of the kept rows | `r` holds the atoms `20` and `30` |
| `(select {r: (as 'LIST v) from: T by: k})` | per group | one `LIST` per group, holding that group's boxed cells |
| `(update {w: (as 'LIST v) from: T})` | whole column | `w` is a `LIST` column of i64 atoms |
| `(update {w: (as 'LIST v) from: T where: (> v 15)})` | whole column | `type` error `update: a new column under where: must be a typed vector, got LIST` |

Casting a LIST to a typed vector (any target, `STR` included) reads one value
per cell. An atom cell is cast as an atom. A cell that is itself a vector or a
LIST is read as follows:

- a one-element cell is its element, null when the inner vector marks it null
  (`(as 'I64 (list [1] [2]))` is `[1 2]`);
- an empty cell is the target type's null (`(as 'I64 (list [1] ()))` is
  `[1 0Nl]`). `BOOL` and `U8` have no null, so for them it is `false` and
  `0x00`. An empty cell is not checked against the target, so
  `(as 'I64 (list (guid 0)))` is `[0Nl]`;
- a longer cell is a `type` error. The cast does not format or flatten a
  whole inner collection into one cell.

Casting to `STR` produces a flat string vector by the same rule:
`(as 'STR (list [1] 'a))` is `["1" "a"]`.

A cast of a LIST column in a query is this cast of the whole column, on
every route: a select projection, under `where:` (of the rows it keeps),
`update` and `by:`. With `T: (table [c] (list (list [1] () 3)))`,
`(select {r: (as 'F64 c) from: T})` gives `r` `[1.0 0Nf 3.0]`, as
`(as 'F64 (at T 'c))` does.

```lisp
; Cast an integer vector to float
(as 'f64 [1 2 3])     ; [1.0 2.0 3.0]

; Cast a float vector to integer
(as 'i64 [1.5 2.7 3.9])  ; [1 2 3]
```

## 2. The `type` Function { #type-function }

The `type` function returns the type name of a value as a symbol. For vectors, it returns the element type.

```lisp
(type 42)                ; 'i64
(type 3.14)              ; 'f64
(type "hello")           ; 'str
(type 'hello)            ; 'sym
(type true)               ; 'b8
(type [1 2 3])           ; 'I64  (uppercase = vector type)
(type [AAPL GOOG])       ; 'SYM
(type [1.0 2.0])         ; 'F64
(type 2024.01.15)        ; 'date
(type 12:30:00.000)      ; 'time
```

!!! note "Note"

    `type` returns lowercase for atoms (`'i64`, `'f64`, `'sym`, `'b8`) and uppercase for vectors (`'I64`, `'F64`, `'SYM`). The cast function `as` accepts both `'sym` and `'symbol`.

For tables, `type` returns `'TABLE`:

```lisp
(type (table [a] (list [1])))  ; 'TABLE
```

Use `type` to branch on value types at runtime or to validate input before casting.

## 3. Implicit Coercion Rules { #implicit-coercion }

Rayfall performs automatic type promotion in certain contexts. These coercions happen silently — no explicit `as` needed.

!!! note "Coercion rules"

    - **One promotion table:** `+ - * div %` and the two-argument `min` and `max` take their result type from the operand types alone, the same for atoms, vectors and `select` / `update` columns (with or without `where:` and `by:`), and the same with the operands swapped. The full table for every pair is in [Result types](../language/math.md#result-types). Among the integers, **b8 < u8 < i16 < i32 < i64** and the wider type wins: `(+ 2h 3i)` is i32, `(+ true 0xff)` is u8. Any float operand gives f64, except that two f32 operands keep f32: `(+ 1 2.0)` is f64, and so is `(+ (as 'F32 [1 2]) 1)`, an f32 beside an i64.
    - **Same width keeps the width:** two operands of one integer type give that type, and the result wraps there as i64 does: `(+ 0xff 0x01)` is `0x00`, `(* 300h 300h)` is `24464`, `(* 50000i 50000i)` is `-1794967296`. Cast an operand first (`(* (as 'I64 x) x)`) to compute wider. A query computes the same values: `(select {r: (* x x) from: t})` over an i16 column is an i16 column. For i16, i32 and i64, the minimum value is the null sentinel, so a result that wraps exactly onto it is that null: `(+ 32767h 1h)` is `0Nh`. Vector and indexed reads agree even when neither input contains a null: `(nil? (+ [2147483647i 5i] [1i 0i]))` is `[true false]`. `fill` and aggregates treat the generated null as missing. Cast to a wider type first when a result can reach the minimum. A query also narrows a chain of i16 or i32 `+`, `-` and `*` after every step, so a step that wraps onto the minimum gives the null; when the columns carry bounds that prove no step can wrap or reach the minimum (a chunk zone from a CSV or Parquet import or a splayed load, `.idx.zone`, sorted order, or compressed-column statistics), it computes the chain in i64 and narrows once, with the same answers. An explicit `as` follows the same rule (see [Null Semantics in Casting](#null-semantics)).
    - **f32 op f32 → f32:** `+ - * div % min max` over two f32 values (vectors or atoms) keep f32; `/` answers f64. Mixing f32 with any other type, integer of any width or f64, widens to f64. f32 does not outrank i64: it ranks only against itself. So `(update {f: (+ f 1) from: t})` over an f32 column is a `type` error (the f64 result does not fit back into the f32 column); write `(+ f 1e)` or cast with `as 'F32`. An f32 result of these operators that overflows the f32 range is null, for atoms as for vectors; only a cast with `as 'F32` or an f32 literal saturates (see above).
    - **b8 with b8:** `+ - * div %` of two booleans give i64 (`(+ true true)` is `2`); `min` and `max` of two booleans give b8.
    - **f32 selection keeps f32:** `min`, `max`, `first`, `last` (also as `select` or `by:` columns), the scans `mins`, `maxs`, `mmin`, `mmax`, and `fill` return f32 for an f32 vector. `sum`, `avg`, `med`, `var`, and `dev` widen to f64.
    - **Query `if` arms:** in a `select` or `update`, the two arms of an `if` give one column. Numeric arms take the promotion table; two arms of one temporal type keep it, and a temporal arm beside a null literal keeps its own type. Two different temporal types (DATE, TIME, TIMESTAMP, TIMESPAN) have no common type: `(if c d ts)` raises `type` rather than mixing day and nanosecond counts. Neither has a temporal arm beside a numeric one: `(if c d i)` raises `type` rather than putting the date's day count among the integers. Convert one arm with `as` first, for example `(if c (as 'I64 d) i)` for the raw count. A condition that is one value for the whole column, such as `(> (count i) 2)`, takes one arm for every row, as outside a query, and its arms need no common type ([#2104](https://github.com/RayforceDB/rayforce/issues/2104)); under `by:` such a condition is read over each group's rows and each group takes its own arm ([#2162](https://github.com/RayforceDB/rayforce/issues/2162)), in an `update` by: a symbol or a string arm beside a numeric one included ([#2680](https://github.com/RayforceDB/rayforce/issues/2680)).
    - **bool → 1/0:** Booleans count as 1/0 in arithmetic contexts.
    - **i64 → bool:** In boolean contexts (if, and, or), 0 is false, non-zero is true.
    - **Narrower → wider:** Comparisons across numeric types promote the narrower operand.
    - **No string coercion:** Strings never implicitly convert to numbers. Use `as` explicitly.

```lisp
; Integer + float promotes to float
(+ 1 2.0)               ; 3.0
(* 3 1.5)               ; 4.5

; f32 stays f32 against f32, widens against anything else
(type (+ (as 'F32 [1.5 2.5]) (as 'F32 [1.0 1.0])))  ; 'F32
(type (+ (as 'F32 [1.5 2.5]) 1))                    ; 'F64
(type (min (as 'F32 2.5) 1))                        ; 'f64
(* 3e38e 3e38e)                                     ; 0Ne
(type (min (as 'F32 [1.5 2.5])))                    ; 'f32
(type (sum (as 'F32 [1.5 2.5])))                    ; 'f64
(mins (as 'F32 [2.5 -3.5 0Nf 1.25]))                ; [2.5e -3.5e -3.5e -3.5e]
(fill 0.0 (as 'F32 [2.5 0Nf]))                      ; [2.5e 0.0e]
(fill 3 [0Nf 1.5])                                  ; [3.0 1.5]: fill keeps the vector's type

; The wider type wins, whichever side it is on
(type (+ [1h 2h] [3i 4i]))  ; 'I32
(type (+ [3i 4i] [1h 2h]))  ; 'I32
(type (div 7i 2h))          ; 'i32
(div 7.5 2.0)               ; 3.0

; Same width keeps the width and wraps
(+ 0xff 0x01)            ; 0x00
(* 300h 300h)            ; 24464

; Boolean in arithmetic
(+ 10 true)              ; 11
(+ true true)            ; 2
(sum [true false true])   ; 2

; Boolean context
(if 42 "yes" "no")      ; "yes"
(if 0 "yes" "no")       ; "no"

; Cross-type comparison
(> 5 3.0)               ; true  (i64 promoted to f64)

; String + number: ERROR (no implicit coercion)
; (+ "42" 1)  ; type error — use (+ (as 'i64 "42") 1)
```

## 4. String ↔ Type Conversions { #string-conversions }

Strings can be parsed into numeric, temporal, and symbol types with `as`. Conversely, any value can be cast to a string.

```lisp
; Parse integers and floats from strings
(as 'i64 "42")          ; 42
(as 'f64 "3.14")        ; 3.14

; Number to string
(as 'str 42)            ; "42"
(as 'str 3.14)          ; "3.14"

; Parse date from ISO string (YYYY-MM-DD)
(as 'date "2024.01.15")          ; 2024.01.15

; Parse time (HH:MM:SS.mmm)
(as 'time "12:30:00.000")        ; 12:30:00.000

; Parse timestamp (ISO 8601 input accepted; display uses the `D` separator)
(as 'timestamp "2024-01-15T12:30:00.000")  ; 2024.01.15D12:30:00.000000000

; Boolean to/from string
(as 'str true)           ; "true"
(as 'b8 "true")       ; true  (non-empty string → true)
(as 'b8 "")           ; false (empty string → false)
```

## 5. Null Semantics in Casting { #null-semantics }

Null values propagate through casts to nullable types. BOOL/B8 and U8 have
no null value: a numeric or temporal null casts to `false` for BOOL/B8 and
`0x00` for U8. The result is an ordinary non-null value, consistently for
atoms, vectors, lists, and query column casts, and under every name of the
target (`'BOOL`, `'B8`, `'b8`, `'bool`). Empty strings cast to BOOL/B8 as
`false`. Invalid numeric string parses raise a domain error.

```lisp
(as 'B8 0Nl)             ; false
(as 'B8 [0 0Nl 1])       ; [false false true]
(nil? (as 'B8 0Nl))      ; false
(as 'U8 0Nl)             ; 0x00
(nil? (as 'U8 0Nl))      ; false
```

A cast to BOOL/B8 reads a null the way `if`, `not`, `and`, `or` and `where`
do (see [truth values](../language/math.md#logic)): a null is not true. So
`(not x)` and `(not (as 'B8 x))` agree for every `x`, and a cast mask handed
to `where` leaves the null rows out:

```lisp
(not 0Ni)                       ; true
(not (as 'B8 0Ni))              ; true
(if (as 'B8 0Ni) 1 2)           ; 2
(where (as 'B8 [0Ni 1i]))       ; [1]
```

In a query, `where: (as 'BOOL x)` keeps the rows where `x` is non-zero and
not null, as `where: (and x true)` does.

!!! warning "Changed after 3.6.0"
    Up to and including 3.6.0 a numeric or temporal null cast to `true` for
    BOOL/B8, so `(as 'B8 [0Ni 1i])` was `[true true]` and a cast mask kept the
    null rows. Code that relied on that keeps the null rows by asking for them
    with `nil?`:

    ```lisp
    (or (nil? [0Ni 1i 0i]) (as 'B8 [0Ni 1i 0i]))   ; [true true false]
    ```

    and in a query `where: (or (nil? x) (as 'BOOL x))`.

A cast to I16, I32, DATE or TIME whose result is the target's minimum value
gives that type's null, for an atom as for a vector, a list or a query column:
the minimum is the null sentinel, never a value. This includes an integer that
wraps onto the minimum when it is narrowed: `(as 'I16 [32768])` is `[0Nh]`.
`nil?` reports the cell, and `fill`, `find`, `sum`, `min`, `avg` and sorting
treat it as missing, as they treat any null. A float source does not wrap: it
clamps to the minimum plus one. A string that parses to the minimum raises
`domain`. Cast to a wider type when the minimum is meant as a value.

```lisp
(as 'I16 [-32768 1])                 ; [0Nh 1]
(nil? (as 'I32 [-2147483648 1]))     ; [true false]
(as 'I16 [32768 5])                  ; [0Nh 5]
(sum (as 'I32 [-2147483648 0 2147483647]))  ; 2147483647
(as 'I16 [-32768.0 -40000.0])        ; [-32767 -32767]
(as 'I64 [-2147483648 1])            ; [-2147483648 1]
```

```text
; Casting a typed null produces a typed null
(as 'f64 0Ni)           ; 0Nf  (null i32 → null f64)
(as 'i64 0Nf)           ; 0Nl  (null f64 → null i64)

; Null to string
(as 'str 0Ni)           ; null string

; Invalid string parse → domain error
(as 'i64 "not-a-number")  ; error: domain
(as 'date "bad-date")     ; error: domain
```

!!! note "Null literals by type"

    - `0Ni` — null i32
    - `0Nl` — null i64
    - `0Nh` — null i16
    - `0Nf` — null f64
    - `0Ne` — null f32
    - `0Ng` — null guid (the all-zero GUID)
    - `0Nd` — null date
    - `0Nt` — null time
    - `0Np` — null timestamp
    - `0Nn` — null timespan

    `SYM` has no `0N` literal (`0Ns` does not parse): its null is the empty
    symbol, written `'`. `(nil? ')` is `true`, and it prints as `'`, so a
    printed vector such as `[a ' b]` reads back as the same value. `STR`'s null
    is the empty string `""`, so a query's `first` and `last` skip `""` cells
    as they skip `0Nl` (see [Nulls in a query](../language/math.md#first-last-nulls)).

    Use `nil?` to test for null values: `(nil? 0Ni)` returns `true`.

```lisp
; Null propagation through arithmetic
(+ 0Ni 10)              ; 0Nl  (null propagates; i32 + i64 → i64)
(* 0Nf 2.0)             ; 0Nf

; Null in vectors — sentinel null elements stay null.
; The null literal must match the vector's element type (0Nl for i64).
(+ [1 0Nl 3] 10)          ; [11 0Nl 13]
```

## 6. Symbol vs String { #sym-vs-str }

Rayforce has two string representations with different performance characteristics. Choosing the right one matters for large datasets.

| Feature | RAY_SYM (`'sym`) | RAY_STR (`'str`) |
|---|---|---|
| Storage | Dictionary-encoded (integer indices into global intern table) | Variable-length (inline for 12 bytes or fewer, pooled for longer) |
| Comparison | Integer comparison (fast) | Byte comparison with 4-byte prefix rejection |
| Best for | Categorical data with repeated values (status, country, product) | Unique or freeform text (names, descriptions, URLs) |
| Group-by speed | Very fast (integer hashing) | Slower (string hashing) |
| Memory | Low for high-repeat columns (one copy per unique value) | Proportional to total text length |

```lisp
; Creating symbol and string values
(set s 'Active)         ; symbol literal
(set t "hello world")   ; string literal

; Converting between them
(as 'sym "Active")     ; 'Active
(as 'str 'Active)      ; "Active"

; Symbol vectors (common in tables)
(set statuses ['Active 'Inactive 'Active 'Pending])
(type statuses)          ; 'SYM  (uppercase = vector)
```

!!! note "Rule of thumb"

    Use `'sym` for columns where you expect many repeated values (status codes, categories, tickers). Use `'str` for freeform text (descriptions, addresses, log messages).

## 7. Date/Time Types { #date-time }

Rayforce represents calendar points and clock times with DATE, TIME, and TIMESTAMP, and nanosecond durations with TIMESPAN. All use integer storage:

| Type | Internal | Epoch | Literal Format |
|---|---|---|---|
| `date` | i32 | Days since 2000-01-01 | `2024.01.15` |
| `time` | i32 | Milliseconds since midnight | `12:30:00.000` |
| `timestamp` | i64 | Nanoseconds since 2000-01-01 midnight | `2024.01.15D12:30:00.000000000` |
| `timespan` | i64 | Nanoseconds of duration | `1D`, `0D01:00:00.000000000` |

`date` and `time` are 32-bit counts (of days and of milliseconds). A `time`
is not limited to one day: `48:00:00.000` and negative values are valid, up to
about ±596 hours. A result of integer arithmetic past the 32-bit range keeps
its low 32 bits, the same for an atom and for a vector cell, so
`(* 25 24:00:00.000)` is `-593:02:47.296`; a `time` moved by a TIMESPAN past
that range is null instead.

A `time` and a `timestamp` are points: subtracting two timestamps, or two
times, returns TIMESPAN, and adding a duration to either returns the same
point type (`(+ 20:30:00.000 0D09:30:00)` is `30:00:00.000`; a time does not
wrap at 24 hours, and a result past its 32-bit range is null). Two points do
not add: `time + time`, like `timestamp + timestamp` and `date + date`, is a
type error. Adding or subtracting an integer still counts the type's own unit
(milliseconds for a `time`). Cast a difference with `as 'I64` when an integer
nanosecond count is needed. A duration may also be scaled by an integer, or
used as an `xbar` width for a timestamp or a time (`(xbar 10:37:00.000
0D00:15:00)` is `10:30:00.000`). A time has no quotient by a duration: `div`
and `/` of a time by a TIMESPAN are type errors. See [Timespan](timespan.md) for operator result
types and migration details.

Subtracting two dates returns an I32 count of days, so a date plus the
difference of two dates is a date again (`d0 + (d - d0)` is `d`).
A date plus or minus a time, or a duration, is a timestamp
(`(+ 2024.01.15 09:30:00.000)` is `2024.01.15D09:30:00.000000000`); a result
outside the timestamp range (about 1708 to 2292) is null, as is one with a
null side. A timestamp plus or minus a time or a duration wraps instead.

**Date arithmetic:**

```lisp
; Add days to a date
(+ 2024.01.15 1)        ; 2024.01.16
(+ 2024.01.15 30)       ; 2024.02.14

; Subtract dates to get days between (an i32 day count)
(- 2024.01.15 2024.01.01)  ; 14

; Create a date range
(+ 2024.01.01 (til 7))   ; [2024.01.01 2024.01.02 ... 2024.01.07]
```

**Time arithmetic:**

```lisp
; The difference of two times is a duration
(- 10:30:00.000 09:30:00.000)      ; 0D01:00:00.000000000

; A time moved by a duration is a time, past 24 h if need be
(+ 20:30:00.000 0D09:30:00)        ; 30:00:00.000

; Integers count milliseconds
(+ 10:30:00.000 1500)              ; 10:30:01.500

(+ 20:30:00.000 09:30:00.000)      ; error: type
```

**Casting between temporal types:**

```lisp
; Date to timestamp (midnight)
(as 'timestamp 2024.01.15)  ; 2024.01.15D00:00:00.000000000
(as 'timestamp 0Nd)         ; 0Np: a null date is a null timestamp
; a date outside the timestamp range (about 1708 to 2292) saturates to the
; largest or smallest timestamp

; Timestamp to date (strips time) — note the `D` separator in the literal
(as 'date 2024.01.15D12:30:00.000)  ; 2024.01.15

; Date to integer (days since epoch)
(as 'i64 2024.01.15)      ; 8780
```

## 8. GUID Type { #guid }

GUIDs are 16-byte unique identifiers displayed as hex strings. They are useful for primary keys, correlation IDs, and distributed systems.

`guid` takes a **count** and returns a GUID *vector* of that length:

```lisp
; Generate N random GUIDs
(guid 0)                  ; []                      (empty vector)
(guid 1)                  ; [daa76c35-...-dfb2fcab]  (one random GUID; random each time)
(guid 3)                  ; three random GUIDs

; GUIDs support equality comparison
(set g (guid 1))
(== g g)                  ; [true]

; Type check
(type (guid 1))           ; 'GUID  (uppercase = vector)
```

## 9. `sym-name` Function { #sym-name }

The `sym-name` function resolves integer symbol IDs into symbols. Given a symbol atom, it returns the symbol unchanged. Given an i64 (a raw sym table index), it returns the corresponding symbol.

```lisp
(sym-name 'hello)        ; 'hello  (passthrough)
(sym-name 0)              ; resolves sym ID 0 to its symbol

; Useful for building dynamic strings from symbols
;; To get a string from a symbol, use cast:
(as 'str 'hello)          ; "hello"
```

## 10. Practical Examples { #practical-examples }

### CSV Type Fixing

After loading a CSV, columns often arrive as strings. Cast them to proper types:

```lisp
; Load CSV (all columns as strings by default)
(write "/tmp/rayforce-types-trades.csv"
  "sym,price,qty,date\nAAPL,150.5,100,2024.03.01\nGOOG,2800.0,50,2024.03.10\n")
(set raw (.csv.read [STR STR STR STR] "/tmp/rayforce-types-trades.csv"))

; Cast columns to proper types
(set trades (table [price qty date sym]
  (list (as 'f64 (at raw 'price))
        (as 'i64 (at raw 'qty))
        (as 'date (at raw 'date))
        (as 'sym (at raw 'sym)))))
```

### Date Arithmetic for Analytics

```lisp
; Find records in the last 30 days
(set today 2024.03.15)
(set cutoff (- today 30))

(select {from: trades where: (>= date cutoff)})
```

### Building Typed Vectors

```lisp
; Build a date vector from strings
(set dates (as 'date ["2024.01.01" "2024.02.01" "2024.03.01"]))
; [2024.01.01 2024.02.01 2024.03.01]

; Build a symbol vector from strings
(set categories (as 'sym ["A" "B" "A" "C"]))
; ['A 'B 'A 'C]
```

### Type-Safe Table Construction

```lisp
; Construct a well-typed table
(set orders (table
  [id product price date]
  (list
    [1 2 3]
    ['Widget 'Gadget 'Widget]
    [9.99 24.50 9.99]
    (+ 2024.01.01 [0 1 2]))))

; Inspect the table shape. On a table, `meta` reports only the kind and the
; column count — it does not return per-column types.
(meta orders)
; {type:TABLE len:4}   (len = number of columns)

; To see a single column's element type, use `type`:
(type (at orders 'price))   ; 'F64
```

## Next Steps

- [**Data Types**](../data-types/index.md) — Full reference for all Rayforce types
- [**Math Operations**](../language/math.md) — Arithmetic, aggregation, and rounding functions
- [**String Operations**](../language/string.md) — upper, lower, trim, substr, replace, concat, like
- [**Select Queries**](../queries/select.md) — Filtering, grouping, and projecting with select
