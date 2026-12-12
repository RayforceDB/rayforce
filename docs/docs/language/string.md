# String Operations

Complete reference for string manipulation in Rayforce — from basic transforms to pattern matching, covering both RAY_SYM and RAY_STR column types.

## RAY_SYM vs RAY_STR

Rayforce provides two distinct string column representations, each optimized for different workloads. Choosing the right type is critical for performance.

### RAY_SYM — Dictionary-Encoded Symbols

`RAY_SYM` columns store strings as integer indices into a global intern table. Ideal for **low-cardinality** categorical data (country codes, status flags, product categories).

- **Adaptive-width indices** — 8, 16, 32, or 64-bit integers depending on dictionary size
- **Equality comparison** is a single integer compare — O(1)
- **Group-by** on SYM columns uses direct index lookup instead of hashing
- **Memory efficient** — each row stores only 1–8 bytes regardless of string length
- **Global intern table** — symbols are shared across all columns and tables

```lisp
; Create a table with a SYM column
(set t (table [region name]
  (list [US EU US APAC] ["Alice" "Bob" "Ada" "Chen"])))
(type (at t 'region))
```

### RAY_STR — Variable-Length Strings

`RAY_STR` columns store variable-length strings with a hybrid inline/pool layout. Best for **high-cardinality** or **unique** text data (names, descriptions, URLs).

- **SSO (Small String Optimization)** — strings of 12 bytes or fewer are stored inline in the 16-byte `ray_str_t` element, requiring zero indirection
- **Pool storage** — strings longer than 12 bytes are written to a per-vector pool; the element stores a 4-byte offset and 4-byte length, plus a **4-byte prefix** copied inline for fast comparison rejection
- **Fast comparison rejection** — the 4-byte prefix allows most unequal comparisons to short-circuit without following the pool pointer
- **Per-vector pool** — each RAY_STR vector has its own pool; `col_propagate_str_pool()` shares pools between source and destination during execution

```lisp
; STR columns are used for unique/high-cardinality text
(set names ["Alice" "Bob" "Charlie"])
(type names)
```

!!! note "When to use which?"
    Use `RAY_SYM` for columns with fewer than ~65K unique values (status codes, categories, tickers). Use `RAY_STR` for free-text, names, addresses, or any column where most values are unique. The CSV reader auto-detects: columns with a high repeat ratio become SYM, others become STR.

## Null Propagation

String operations in Rayforce follow these null semantics:

- **Null input produces null output** — if any required input row is null, the output row is null
- **`replace`'s `from` and `to` are text, not null inputs.** A `""` input row gives `""`, but an empty `to` deletes each match, `(replace "ab" "a" "")` is `"b"`, and an empty `from` matches nothing, `(replace "ab" "" "Q")` is `"ab"`. The same holds in a query, keyless, under `where:` and `by:`, and in `update`
- **`concat` is the exception: the null is empty text.** `""` (and the SYM null `'`) joins as no characters, wherever it comes from: a literal, a column's cell or an expression. `(concat "" "a")` is `"a"`, and in a query `(concat s "!")` over `["x" ""]` is `["x!" "!"]` and `(concat s "")` is `["x" ""]`; the SYM null joins as no characters in a query `concat` of three or more operands. A row is `""` only when every operand is empty
- Null propagation applies uniformly to both RAY_SYM and RAY_STR columns
- Null state is carried through the execution pipeline per morsel (1024 elements)

`""` is the STR/SYM null: `strlen` maps it to a null length, `sum` and `avg` skip it, and the `avg` of an all-empty group is null.

In the C API DAG, null propagation is handled automatically per morsel. String transformation opcodes (STRLEN, UPPER/LOWER/TRIM, SUBSTR, REPLACE) propagate nulls: null input rows produce null output rows. CONCAT reads a null operand as empty text, as the `concat` builtin does.

## String Functions

Rayfall exposes the common string transforms as direct builtins. On vector inputs, `upper`, `lower`, `trim`, `substr`, and `replace` are lazy-aware and use the same morsel-based DAG opcodes that query expressions use. `str-find` uses the thread pool for large direct vector searches. `ilike` is a query form (see `like`) and a C API DAG opcode.

### concat

**`(concat a b)`** — binary

Concatenates two string arguments. Works on string atoms and vectors element-wise.
The STR null `""` is empty text here, not a null that nulls the result, the
same in a direct call and on every query route (projection, `where:`, `by:`,
`update`). A direct call takes two arguments; inside a query, `concat`
takes 2 to 255 operands on every route, a `by:` projection and a helper
included, and joins them left to right: `(concat s "-" u)`.

In a query, strings join row by row, as do three or more operands, symbols
included. Two strings that read no row (literals, names holding them, pure calls on
them) are the direct call's one text value instead:
`(first (concat "ab" "cd"))` is `"a"` in a select, as outside one, and in
each group under `by:`
([#2679](https://github.com/RayforceDB/rayforce/issues/2679), [#2689](https://github.com/RayforceDB/rayforce/issues/2689), [#2694](https://github.com/RayforceDB/rayforce/issues/2694)). A `concat` of two operands with a symbol operand, a column or an
atom, answers as the direct call on the same values ([#2051](https://github.com/RayforceDB/rayforce/issues/2051)): a string beside
symbols is a `type` error and a symbol is appended, so over a symbol column
`y` of three rows `(concat y 'x)` is a four-item output alone and a `length`
error beside the rows. An operand is judged by the value it gives, an `if`
giving the symbol column or a cast `(as 'SYM s)` included, and a helper whose
body is such a `concat` answers as that `concat`, whatever its arguments. To join names row by row, join them as
strings and cast back:

```lisp
(select {r: (as 'SYM (concat (as 'STR y) "x")) from: t})
(select {r: (as 'SYM (concat (as 'STR y) "-" (as 'STR z))) from: t})
```

```lisp
(concat "hello" " world")   ; "hello world"
(concat "" "a")             ; "a"
(concat ["x" ""] "!")       ; ["x!" "!"]
(concat ["x" ""] "")        ; ["x" ""]
```

### like

**`(like str pattern)`** — binary · element-wise

Case-sensitive glob pattern matching. Returns a boolean (or boolean vector for vector input). Supports `*` (match any sequence of characters) and `?` (match any single character). Works on both RAY_SYM and RAY_STR columns. The pattern is a string atom, written or computed (`(like name (first p))`), matched against every row; or a string column or vector, matched row by row, each row's text against that row's pattern (`(like name pat)` with `pat` a STR column), with a `length` error when the two have different lengths. Any other pattern, a symbol, a SYM column or a number, is a `type` error, in a query as in a direct call. A query's `ilike` takes its pattern the same way.

`(ilike str pattern)` is the case-insensitive match (ASCII case folded on both sides). It exists only in a query: in an output, `where:`, `by:` or `update`, whether the planner compiles the clause or evaluates it (beside a condition it does not compile, or row by row in an `if`), and in a helper the query calls. It is reached only as the head of a call: read as a value (assigned, passed to `map`, returned, put in a list) the name is undefined, in a query as outside one. Outside a query the name is undefined, and a local or global of that name is what the name means in a query too.

```lisp
(like "hello world" "*world")

(like "hello world" "hello*")

(select {from: t where: (like name "A*")})
; Returns all rows where name starts with "A"
```

### upper / lower / trim

**`(upper x)`**, **`(lower x)`**, **`(trim x)`** — unary · atom/vector · lazy-aware

Transforms string or symbol atoms and vectors. `trim` removes leading and trailing whitespace.

```lisp
(upper "Abc42")
(lower 'AbC)
(trim [" a " "\tb\t" ""])
```

### substr

**`(substr str start len)`** — variadic · atom/vector · lazy-aware

Extracts a substring using a 1-based start position and a length. Start values below 1 clamp to the first byte. Negative lengths consume through the end. `start` and `len` may be integer or `F64` atoms, or `I64`, `I32` or `F64` vectors with one value or one per element of the text; an atom text is one element, so a vector of one value beside it is that value (`(substr "abcdef" [2] 3)` is `"bcd"`, and a null in it gives an empty result), and a vector of any other length beside it is a `type` error, unless the other of start and length is null, which gives an empty result as it does beside any start or length. A float is read as its integer, as `2.7` is `2`, and a null float as a null, which gives an empty result; a float beyond the `I64` range is read as the largest or most negative integer, so `1e300` starts past the end and `-1e300` at the first byte. A start or length computed in place, such as `(sum n)`, is read by its value. Anything else, such as a string, a date or an `I16` vector, is a `type` error, and a vector of another length is a `length` error. A query takes them the same way: a column of `I16`, `U8` or `BOOL` is a `type` error there too, while an atom such as `(as 'I16 2)` or `(as 'I32 2)` is its value, beside an atom text too. A start or length that reads no row and is not a number written in place, such as `[1 2 3 4]`, `(til 4)`, `(at [3 2] [0])` or a name, is given to `substr` whole with the whole text column, as the direct call over the column takes it, in select as in update and beside an output read row by row, so a vector of another length is the direct call's `length` error. An atom text beside a start or length read per row, such as `(+ n 0)`, is that text beside the whole column: the direct call's `type` error, or, beside a null start or length, its empty text in every row ([#2084](https://github.com/RayforceDB/rayforce/issues/2084)). Under `by:`, a start or length built on the group's aggregates, such as `(max n)`, `(sum n)` or `(- (max n) 1)`, is one value per group, and beside an atom text each group answers the direct call on its own value, through an alias of `substr` or a lambda written in place too, as for the other builtins described in [select](../queries/select.md): `(select {r: (substr "abcdefgh" (max n) 3) from: t by: k})` gives one text per group, a symbol text one symbol per group, and a null start or length an empty text per group, as `update` gives for each of the group's rows ([#2106](https://github.com/RayforceDB/rayforce/issues/2106)).

```lisp
(substr "abcdef" 2 3)
; "bcd"

(substr ["abcdef" "xyz"] [1 2] [3 9])
; ["abc" "yz"]
```

### replace

**`(replace str from to)`** — variadic · atom/vector · lazy-aware

Replaces all occurrences of `from` with `to`. The `from` and `to` arguments must be string or symbol atoms. An empty `to` deletes each occurrence; an empty `from` matches nothing and returns the input unchanged; an empty input gives `""`. Under `by:`, a `from` or `to` built on the group's aggregates, such as `(first s)`, is that group's value, and each group answers the direct call on it ([#2106](https://github.com/RayforceDB/rayforce/issues/2106)).

```lisp
(replace "banana" "na" "NA")
; "baNANA"

(replace (upper ["a-b" "c-d"]) "-" "_")
; ["A_B" "C_D"]
```

### split

**`(split str delimiter)`** — binary · element-wise

Splits a string or symbol at each occurrence of the delimiter, a string atom, and returns the parts as a list of strings. A delimiter that is empty, or longer than the input, leaves the input whole. A string vector, a symbol vector or a list of string or symbol atoms splits each element: the result is a list with one entry per element, the list that element splits into. The null string and the null symbol split as the empty string, into `(list "")`. A list item that is not a string or symbol atom is a `type` error. With an integer vector instead of a delimiter, `split` cuts its input at those positions.

```lisp
(split "a,b,c" ",")
; (list "a" "b" "c")

(split "hello world" " ")
; (list "hello" "world")

(split ["a b" "c d e"] " ")
; (list (list "a" "b") (list "c" "d" "e"))

(split ['a.b 'c] ".")
; (list (list "a" "b") (list "c"))
```

### str-find

**`(str-find str needle)`** — binary · atom/vector/list

Returns the first 0-based byte index of `needle` in each string or symbol value. The search is a literal substring match: `?`, `*`, `[`, `]` and `.` are ordinary bytes with no special meaning; use [`like`](#like) for glob patterns. A missing substring returns `0Nl`, matching the collection `find` convention for "not found". Empty `needle` returns `0`. Large string/symbol vectors run through the thread pool and poll cancellation between morsels.

The needle is one string or symbol atom. A vector needle is a `type` error, and so is a string or symbol column as the needle after a string or symbol atom in a query, `(select {r: (str-find "x" c) from: t})`, however the atom is written: a literal, a name or a computed `(at ['x] 0)`, and however `str-find` is spelled: called, through `apply`, an alias or a function that receives it, in a `select` output, beside other outputs, under `where:` and over splayed and parted tables ([#2023](https://github.com/RayforceDB/rayforce/issues/2023), [#2031](https://github.com/RayforceDB/rayforce/issues/2031)). Over no kept row or an empty table the atom raises it too, one a lambda gives, `(f)`, included: the lambda runs once there, as its body written in place does ([#2126](https://github.com/RayforceDB/rayforce/issues/2126)). The refusal follows the column's cell itself, so a fresh copy of it made inside a lambda, `(fn [c] (str-find 'x (de (ser c))))`, is one value and is searched as one. `map`, `pmap`, `map-left` and `map-right` give their function the element a column's cell stands for, so through them `str-find`, `in` and `not-in` answer as outside a query with the columns as values: `(select {r: (map str-find "x" c) from: t})` answers, and `(map-left str-find s c)` is the `type` error, as `(map-left str-find S C)` is. The same holds where a helper reads the column, whether the planner inlines the helper or calls it per row (after it calls another lambda, or recursively), and where the query names the column quoted, `(str-find 'x 's)` ([#2043](https://github.com/RayforceDB/rayforce/issues/2043)). Under `by:`, a needle built on the group's aggregates beside a text that holds none, `(str-find "abc" (first s))`, is that group's needle, and each group answers the direct call on it ([#2106](https://github.com/RayforceDB/rayforce/issues/2106)).

```lisp
(str-find "banana" "na")
; 2

(str-find ["banana" "cab" ""] "a")
; [1 1 0Nl]
```

### str-join

**`(str-join items delimiter)`** — binary

Joins string or symbol atoms, vectors, or lists using a string/symbol delimiter. The result is a string atom. Empty inputs produce `""`; a single item is returned without adding the delimiter.

```lisp
(str-join ["2026" "04" "16"] "-")
; "2026-04-16"

(str-join (list "a" 'b "c") "/")
; "a/b/c"
```

In a query, `str-join` of a column joins the whole column, or each group's
rows under `by:`, into one text, as the direct call on the column does (see
[Joining a column with `str-join`](../queries/select.md#joining-a-column-with-str-join)).
To join each cell on its own, map over the column:
`(map (fn [x] (str-join x "-")) l)`. A call around the joined text gives
what the same call around an aggregate gives, and a helper whose body
joins a column answers as that body written in place, in an arm of an `if`
too.

### format

**`(format fmt ...args)`** — variadic

Formats values into a string using a format template. Each `%` placeholder is replaced with the next stringified argument in order. Useful for building display strings or log messages.

```lisp
ray> (format "Hello, %!" "world")
"Hello, world!"

ray> (format "% + % = %" 1 2 3)
"1 + 2 = 3"
```

In a query, `format` is element-wise: over a column it renders each row's value, one string per row, on every route (a projection, `update`, a `by:` output or key, an aggregate's argument, `where:`), so `(update {v: (format "%-%" s u) from: t})` gives `"x-a"` for the row where `s` is `"x"` and `u` is `"a"`. Any other argument (a bound vector, an aggregate) is one value. Outside a query a vector is a value like any other and is rendered whole: `(format "%" [1 2])` is `"[1 2]"`.

### repr

**`(repr value [max-bytes])`**

In a query `repr` is element-wise, as `format` is: over a column it writes each row's value.

Returns Rayfall source text that reads back to the same value. Unlike
`format`, `repr` preserves narrow integer types, the shortest exact
floating-point text (including negative zero), symbols of any spelling, GUIDs,
empty typed vectors and the generic list, dictionary and table kinds. The text
is evaluable with `(eval (parse ...))` and is the text
[`read-value`](read-value.md) reads without evaluating anything.

```lisp
ray> (repr [1i 2i])
"[1i 2i]"

ray> (repr (dict ['a 'b] [1 2]))
"(dict (as 'SYM (list \"a\" \"b\")) (list 1 2))"

ray> (repr (list 1h "x" 'a))
"(list 1h \"x\" (as 'SYM \"a\"))"
```

`repr` fails with a `format` error for values that have no data text:
functions, builtins and error values, including when they are nested. Output
beyond `max-bytes` (default 8 MiB) is a `limit` error, never a truncated
string.

## String Operations in the DAG

When using the C API, string operations are available as DAG opcodes. These are fused into morsel-driven execution alongside arithmetic and comparison operations.

| Opcode | C API | Description |
|---|---|---|
| `OP_UPPER` | `ray_upper(g, a)` | Uppercase transform |
| `OP_LOWER` | `ray_lower(g, a)` | Lowercase transform |
| `OP_STRLEN` | `ray_strlen(g, a)` | String byte length |
| `OP_TRIM` | `ray_trim_op(g, a)` | Strip leading/trailing whitespace |
| `OP_SUBSTR` | `ray_substr(g, str, start, len)` | Extract substring by position |
| `OP_REPLACE` | `ray_replace(g, str, from, to)` | Replace all occurrences |
| `OP_CONCAT` | `ray_concat(g, args, n)` | Concatenate N strings |
| `OP_LIKE` | `ray_like(g, input, pattern)` | Case-sensitive glob pattern match (`*`/`?` wildcards) |
| `OP_ILIKE` | `ray_ilike(g, input, pattern)` | Case-insensitive glob pattern match |

### C API Example

```c
/* Filter rows where upper(name) LIKE "A*" and compute strlen */
ray_graph_t* g = ray_graph_new(table);

ray_op_t* name    = ray_scan(g, "name");
ray_op_t* up_name = ray_upper(g, name);
ray_op_t* pattern = ray_const_str(g, "A*", 2);
ray_op_t* pred    = ray_like(g, up_name, pattern);

ray_op_t* filt_name = ray_filter(g, name, pred);
ray_op_t* name_len  = ray_strlen(g, filt_name);

/* Execute — upper, like, filter, strlen all fused into one morsel pass */
ray_t* result = ray_execute(g, ray_optimize(g, name_len));
```

## String Pool Internals

Understanding the internal layout helps explain performance characteristics of string operations.

### ray_str_t Element Layout (16 bytes)

| Bytes | Inline (SSO) | Pool Reference |
|---|---|---|
| 0–3 | String data [0..3] | 4-byte prefix (first 4 bytes of string) |
| 4–7 | String data [4..7] | Pool offset (uint32_t) |
| 8–11 | String data [8..11] | String length (uint32_t) |
| 12–15 | Length + flag | Length + flag (high bit = 1 for pool) |

!!! note "SSO threshold"
    Strings of 12 bytes or fewer are stored entirely within the 16-byte element — no heap allocation, no pointer chase. The majority of real-world strings (tickers, codes, short names) benefit from this optimization. Access via `ray_str_vec_get()` returns a pointer to the inline data or pool data transparently.

### Hash and Comparison

String hashing uses `ray_str_t_hash()` which operates directly on the element bytes. Comparison via `ray_str_t_cmp()` / `ray_str_t_eq()` first compares the 4-byte prefix for fast rejection, then falls through to a full byte comparison only when prefixes match. This makes hash joins and group-by on string columns significantly faster than naive approaches.

### Dictionary-Encoded Symbol Width

`RAY_SYM` columns use adaptive-width integer indices to minimize memory:

| Dictionary Size | Index Width | Bytes per Row |
|---|---|---|
| ≤ 255 | 8-bit | 1 |
| ≤ 65,535 | 16-bit | 2 |
| ≤ 4,294,967,295 | 32-bit | 4 |
| Larger | 64-bit | 8 |

Width is set at column creation via `ray_sym_vec_new(sym_width, capacity)` where `sym_width` is 1, 2, 4, or 8. The CSV reader picks the narrowest width that fits the observed cardinality.
