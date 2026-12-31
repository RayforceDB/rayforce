# Select, Update, Insert & Upsert

Query, mutate, and manage table data with Rayfall's declarative query syntax. All query forms compile to a fused DAG for morsel-driven parallel execution.

## Select

The `select` form is the primary way to query tables. It supports projection, filtering, computed columns, and group-by aggregation through a single dictionary argument.

### Basic Projection

Select all columns from a table (identity query):

```lisp
; Create a sample table
(set t (table [sym price volume]
    (list [AAPL GOOG MSFT] [150 280 420] [500 400 900])))

; Select all rows and columns
(select {from: t})
; sym  price volume
; ---  ----- ------
; AAPL   150    500
; GOOG   280    400
; MSFT   420    900
```

`from:` is evaluated once, before the rest of the query. A list it evaluates to is not run as code; it raises `type`: `(select {from: (list (quote set) (quote zz) 5)})` raises `type` and leaves `zz` unset, whatever the outputs read ([#2582](https://github.com/RayforceDB/rayforce/issues/2582)). A symbol it evaluates to raises `type` too, as the symbol written there does: `(select {d: c.dd from: (first [t])})` raises the error `(select {from: 't})` raises, whichever names the outputs read; a select reads no table by name. In an `update`, a symbol names the table it updates in place ([#2584](https://github.com/RayforceDB/rayforce/issues/2584)).

Select specific columns with computed expressions:

```lisp
(select {from: t sym: sym notional: (* price volume)})
; sym  notional
; ---  --------
; AAPL    75000
; GOOG   112000
; MSFT   378000
```

When building a query with `list`, you can use the same expression twice,
as in `(list '+ e e)`. In a select without `by:`, the planner can reuse
the result of checking that expression for free vectors when it needs
no substitution. Both occurrences still run, including any effects
inside `e` ([#3327](https://github.com/RayforceDB/rayforce/issues/3327)).

Each output names one column of the result, so two outputs of one name, or a
`by:` key named twice, are a `domain` error:
`(select {x: price x: volume from: t})` raises one that names `x`. The
query's clauses may repeat: `asc:` and `desc:` sort in the order
written, and a repeated `from:`, `where:`, `by:` or `take:` uses the first.

### Projections that build on earlier projections

A projection sees every projection defined before it in the same `select`,
by its alias — as a bare name or as a literal symbol:

```lisp
(select {from: t sym: sym notional: (* price volume) nn: (+ notional 1)})
; sym  notional nn
; ---  -------- ------
; AAPL    75000  75001
; GOOG   112000 112001
; MSFT   378000 378001
```

The alias is bound after its own expression, so an alias that shadows a
source column reads the source in its own definition and the new column in
every projection after it:

```lisp
(select {from: t price: (* price 2) p2: (+ price 1)})
; price p2
; ----- ---
;   300 301
;   560 561
;   840 841
```

That applies to arithmetic on the alias, as `p2` above shows. Inside an
aggregate in a select without `by:`, which of the two an alias that shadows
a source column reads depends on the other outputs of the select, so do not
rely on it; give the alias a name that is no source column. The next
section has the examples.

Inside an aggregate, `my.X` can read the `X` member of a dictionary produced
by an earlier projection ([#2793](https://github.com/RayforceDB/rayforce/issues/2793)).
The aggregate sees the entire member, even when the group has fewer rows
or the global `my.X` holds a different vector.

```lisp
(set t (table [v g] (list [1 2 3 4] [0 0 0 1])))
(set my (dict ['X] (list [10 20 30])))
(at (select {my: (dict ['X] (list [1 2])) n: (count my.X) from: t by: g}) 'n) ; [2 2]
(at (select {my: (dict ['X] (list [1 2])) n: (count my.X) from: t}) 'n) ; [2]
```

A parameter named `my` still takes precedence over that alias. In a keyless
select, a visible `let` binding of `my` or `my.X` can also hide the alias. Without
`by:`, if the source has a column literally named `my.X`, `(first my.X)`
reads that column rather than looking up `X` in the alias. As with other
[column aggregates](../language/math.md#first-last-nulls), it skips nulls:
`[0Nl 22 33 0Nl]` gives `22` for `first` and `33` for `last`.

Without `by:`, a later aggregate can read the single value of an earlier
scalar aggregate such as `sum`, `count`, `min` or `avg` of a numeric column.
Give the output a name that differs from every source column. In the
first two queries, the plain name `my` reads the sum, even inside arithmetic.
Avoid mixing the alias and a source column in the same aggregate argument.
In the third query, `(+ my v)` uses the global `5` and the first value
`300`, giving `305`.

```lisp
(set t (table [v g] (list [300 100 200 400 500 600] [0 1 2 0 1 2])))
(set my 5)
(at (select {my: (sum v) r: (first my) from: t}) 'r)       ; [2100]
(at (select {my: (sum v) r: (count (+ my 0)) from: t}) 'r) ; [1]
(at (select {my: (sum v) r: (first (+ my v)) from: t}) 'r) ; [305]
```

If `where:` keeps no rows or the source is empty, the sum is still one
value. In this example `(first my)` then gives `0` and `(count my)` gives `1`.

In tests, `(first (+ my 0))` still returns the sum after 64 nested
additions of zero. The available stack varies by build and thread, so
no stack size or nesting depth is guaranteed. The parser separately
limits nesting to 1024 levels. On platforms that
report thread stack bounds, if the binding walk detects too little stack
space, `select` raises `limit` with the message
`select: expression nested too deep for this thread's stack`.

The planner sizes its output arrays to the select. Tests cover up to 130
outputs, with `my: (sum v)` followed by separately named `(first my)` and
`(count my)` outputs. These direct outputs do not consume hidden aggregate
slots. The scalar aggregate split still has a 64-slot limit for hidden
aggregates in arithmetic. The vector binding case below sizes storage by
the reductions in independent scalar arithmetic instead: `(+ (sum x) 1)`
uses one slot, `(+ (sum x) (max x))` two. Even 33 such pairs leave the
vector in one cell, with or without a `where:` keeping rows.

When `first` or `last` selects a vector from a list column, a later aggregate
can read the vector itself. Independent scalar aggregate arithmetic keeps
that vector in one cell, and so does arithmetic around a reduction of the
vector, inline as `(+ (sum a) 1)` or `(+ (count a) (sum x))` or named as
`s: (sum a) r: (+ s 1)`: one
row, as a bare `(sum a)` gives, with or without `where:`
([#2793](https://github.com/RayforceDB/rayforce/issues/2793)). Arithmetic
on the vector itself, `(+ a 1)`, or with another vector, `(+ (sum a) [1 2 3])`,
produces rows instead, and `a` is then its cell on each of those rows. A
head that is not elementwise arithmetic, as in `(if (> (sum a) 3) 1 0)` or
`(as 'F64 (sum a))`, and a constant output such as `k: 5` read no rows:
beside them `a` is still one cell, with or without `where:`. Beside an
output that reads the rows, `a` is the cell on every row, whatever its
length: `(select {c: v q: (first l) from: tl})` with `v` `[1 2 3 4]` and a
first cell `[1 2 3]` is a `LIST` column holding `[1 2 3]` on each of the
four rows, and `(last l)` with the cell `[7]` holds `[7]`, not `7`; a cell
that is an atom, a string included, is that atom on each row. Earlier
versions read the cell as the rows, which raised `ragged columns` when its
length differed from the row count; `(raze (first l))` still gives those
rows, beside `c: v` as beside `k: 7`, and raises `length` when the cell's
length differs from the row count. A
parameter or a `let` holding an atom, `z` in `(+ (count a) z)`, is one
value as the literal `3` is; one holding a vector gives rows. Inside a
function, an output named like a parameter or a `let`, `r: (+ (sum a) 1)`
in `(fn [r] …)`, is the output's value, not the local's. A later output
naming an earlier arithmetic output, `r: (+ b 1)` after `b: (+ (sum x) 1)`,
reads that output's value, never a global `b`; so does `r: (+ b (sum x))`
after `b: (+ (sum a) 1)`, which gives what `s: (sum x) r: (+ b s)` gives. To repeat the one value once
per item of the vector, as earlier versions did, take from the result:
`(take (at R 'r) (count (first (at R 'a))))` with `R` the select's table.

```lisp
(set tl (table [l] (list (list [1 2 3] [4 5]))))
(at (select {a: (first l) r: (count a) from: tl}) 'a) ; (list [1 2 3])
(at (select {a: (first l) r: (count a) from: tl}) 'r) ; [3]
(at (select {a: (first l) r: (first a) from: tl}) 'r) ; [1]
(at (select {a: (last l) r: (count a) from: tl}) 'r)  ; [2]
(at (select {a: (first l) r: (+ (sum a) 1) from: tl}) 'r)        ; [7]
(at (select {a: (first l) s: (sum a) r: (+ s 1) from: tl}) 'r)    ; [7]
(at (select {a: (first l) r: (+ (count a) 1) from: tl}) 'r)      ; [4]
```

The deep arithmetic example above is specific to scalar aliases. A vector
alias more than 32 levels inside an aggregate argument raises a `name`
error, as can a scalar alias under non-elementwise calls such as `reverse`.

The scalar aggregate rule does not cover an intermediate expression
such as `k: (+ a 1)`. Its shape matters, as these examples with `t` show.

```lisp
(at (select {a: (sum v) k: (+ a 1) r: (first k) from: t}) 'r)       ; [2101]
(at (select {a: (sum v) k: (+ a 1) r: (count k) from: t}) 'r)       ; [1]
(at (select {a: (sum v) k: (+ a [1 2 3]) r: (count k) from: t}) 'r) ; [3 3 3]
```

When the output reuses the name of a source column, as `v: (sum v)` does,
arithmetic on `v` in a later output reads the sum:

```lisp
(set t (table [v g] (list [300 100 200 400 500 600] [0 1 2 0 1 2])))
(at (select {v: (sum v) r: (+ v 1) from: t}) 'r)   ; [2101]
```

What an aggregate of `v` reads in that select is not settled, and is not a
guarantee. The current behaviour, recorded only to describe it: with
`{v: (sum v) r: (count v) from: t}`, where every output is an aggregate,
`r` is `[6]`, the source rows. Adding `s: v`, `s: 7` or
`s: (+ (sum g) 1)` changes `r` to `[1]`, the sum; adding another aggregate
such as `s: (sum g)` does not. Either reading may change. Do not rely on
either one in a select without `by:`; give the output a name that is no
source column. With `w: (sum v)`, `(count v)` reads the source column and
`(+ w 1)` reads the sum, beside the other outputs tested here:

```lisp
(at (select {w: (sum v) r: (count v) from: t}) 'r)                  ; [6]
(at (select {w: (sum v) r: (count v) s: (+ (sum g) 1) from: t}) 'r) ; [6]
(at (select {w: (sum v) r: (count v) s: (+ w 1) from: t}) 's)       ; [2101]
```

Only the plain, unquoted name binds this way:

- `(count 'my)` is a quoted symbol, not the output, and still counts the
  source rows.
- A function parameter, a `let` or a captured local named `my` takes
  precedence over an aggregate output `my: (sum v)` inside a later
  aggregate's argument. Inside `(do (if c (let my 5) 0) my)`, the last
  `my` reads `5` if the branch runs and the outer local otherwise. This
  also holds for a chain of conditions and for `try`, and for a function
  made after the branch, `(fn [] my)`, or a query in one: it captures the
  same value unless its own parameter or `let` names `my`. A binding inside
  a nested `do` or function stays in that scope.
  The aggregate answers as it would with the local
  under a name no output has, and no other output, such as `n: 7`, changes
  that ([#3153](https://github.com/RayforceDB/rayforce/issues/3153)). An
  output that is not itself an aggregate call, `my: (* v 2)` or
  `my: (+ (sum v) 1)`, is read rather than the local.
- When the planner knows which arm of an `if` is selected, a reduction in
  the other arm does not set the row count for the selected reduction.
  For example, with `v = [1 2 3 4]`, local `a = 1000` and `flag = true`,
  `a: (sum v) q: a r: ((fn [x] (+ x a)) a) p: (if flag (sum a) (sum 1))`
  gives `10, 10, 20, 1000`. With `where: (> v 2)` it gives `7, 7, 14, 1000`.
  Here the helper in `r` keeps the scalar reduction on one value, just as
  if the parameter were named `zz` and the reduction were `(sum zz)`.
  Without `r`, the scalar spreads over the source rows instead.
  The planner does not run a computed test to determine the row count.
  If an earlier projection raises, the test is not reached.
- Outside an aggregate's argument, a later aggregate that names `my` changes
  nothing. With a local of the name, `r: my`, `(+ my 1)` and a helper's
  `(f my)` read the output `my: (sum v)`; a builtin that takes its argument
  whole, as in `(at my 0)`, `(reverse my)` or `(take my 2)`, reads the
  local. To read one of the two for certain, give the local another name.
  Check the row count after renaming. With `zz` holding `[1 2 3]`,
  `r: (take zz 2)` beside `s: (count zz)` gives one row holding `[1 2]`.
- A single-use inline helper can change the number of rows. With
  `v = [1 2 3 4]` and local `a = 1000`, `a: (sum v) r: ((fn [w] (+ w 1)) a)`
  beside `s: (count a) p: (+ (sum 1) a)` now gives four copies of
  `10, 11, 1, 11` instead of one, matching a renamed local `zz` with
  `s: (count zz)`. With `where: (> v 2)` it gives two copies of `7, 8, 1, 8`.
  To keep one row in these examples, use `(take (select {...}) 1)`.
  Replacing the helper with `(+ a 1)` also changes `p` to `14` or `9`.
- With such a local, a count of the local or a literal vector, `s: (count my)`
  or `s: (count [1 2 3])`, gives `3` for `[1 2 3]`. Replacing the count
  with `3` need not preserve how other outputs are reduced or how many rows
  they give. `r: (take my 2)` beside either count gives two rows, and `r: my`
  reads the output, not the local.
- Evaluation and reduction are separate. With `b = (til 10)` and
  local `a = [7 8 9]`, `a: (sum b) s: (count a) r: (sum (eval (parse text))) n: 7`
  evaluates the parsed expression once. If it increments a counter and
  returns `5`, the sum counts that value ten times: `45, 3, 50, 7`. To use the value directly, bind
  `(let z (eval (parse text)))` before `select` and use `r: z` to get `45, 3, 5, 7`.
  Keep `s: (count a)` in place: precomputing the count can give ten rows.
- For example, with `v = [1 2 3 4]`, a local `my = [1 2 3]` and
  `tot = (fn [x] (sum x))`, the projections `my: (sum v) q: (+ my 1)`
  and `r: (count (tot my))` give one row with `10`, `11` and `1`.
  Replacing `(tot my)` with `(do (let f (fn [] my)) (f))` gives
  `3` for `r` and leaves `q` at `11`.
  Beside `c: v`, `r: (sum (do (if true 5 0)))` gives `5` on each row.
  Replace `c: v` with `x: (take my 2)` and the independent sum reads
  the four rows, as with `x: (take zz 2)` after renaming the local. The
  result is one row with `10`, `[1 2]` and `20`.
- Current planner limitation: with 33 nested `(+ ... 0)` calls around a local `my`, `(count ...)`
  now raises `length` if the vector length differs from the row count,
  even when an earlier output is named `my`. To count the local independently,
  evaluate `(let n (count my))` before `select` and use `r: n`.
- An output written after the aggregate does not bind the name, so the
  aggregate reads the global `my`.
- Under `by:` the same reference is the `domain` error of an aggregate of an
  alias, as the rules below describe, unless a local has the name: the
  aggregate then reads the local. For groups of sizes two and one, a
  three-element local follows the rows and gives counts `[2 1]`. On four
  rows that same local is independent and gives 3 per group.
  This exception is for aggregate arguments only. Outside an aggregate, a
  grouped output reads the earlier output, as it does without `by:`.
  With `v = [1 2 3 4]`, `g = [1 0 1 0]`, `my: (sum v)` and `by: g`,
  `q: my`, `q: (+ my 1)`, `q: (+ (sum v) my)`, a helper's `q: (f my)` and
  an inline `q: ((fn [x] (+ x 1)) my)` give the same result as with the
  local renamed: `[4 6]`, `[5 7]`, `[8 12]` and `[5 7]`. An inline
  closure that captures `my`, `q: ((fn [] (+ my 1)))`, also reads the
  output. A builtin that takes its argument whole, such as `(take my 2)`,
  still reads the local, and a local still hides a source column or a key.
  Before [#3613](https://github.com/RayforceDB/rayforce/issues/3613),
  `q: my` and `q: (+ my 1)` raised `domain`. With a local `my = 5`,
  `(+ (sum v) my)` gave `[9 11]` and the helper forms gave `[6 6]`.
  To keep reading the local, give it another name, as in `(+ (sum v) zz)`.

```lisp
(set t (table [v g] (list [300 100 200 400 500 600] [0 1 2 0 1 2])))
(set my (dict ['X 'Y] (list [10 20 30] 7)))
(at (select {my: (sum v) r: (count my) from: t}) 'r)    ; [1]
(at (select {my: (sum v) r: (first my) from: t}) 'r)    ; [2100]
(at (select {my: (sum v) r: (count (+ my 0)) from: t}) 'r) ; [1]
(at (select {my: (sum v) r: (first my) from: t where: (> v 9999)}) 'r) ; [0]
(at (select {my: (sum v) r: (count 'my) from: t}) 'r)   ; [6]
(at (select {r: (count my) my: (sum v) from: t}) 'r)    ; [2]
((fn [my] (at (select {my: (sum v) r: (count my) from: t}) 'r)) [1 2 3]) ; [3]
((fn [my] (at (select {my: (sum v) n: 7 r: (count my) from: t}) 'r)) [1 2 3]) ; [3]
((fn [my] (at (select {my: (sum v) r: (first my) from: t}) 'r)) [7 8 9]) ; [7]
((fn [my] (at (select {my: (sum v) r: (+ my 1) s: (count my) from: t}) 'r)) [1 2 3]) ; [2101]
((fn [my] (at (select {my: (sum v) r: (at my 0) s: (count my) from: t}) 'r)) [1 2 3]) ; [1]
((fn [my] (at (select {my: (sum v) r: (take my 2) s: (count my) from: t}) 'r)) [1 2 3]) ; [1 2]
((fn [my] (at (select {my: (sum v) r: (+ my 1) s: (count [1 2 3]) from: t}) 'r)) 1000) ; [2101]
(at (select {my: (sum v) r: (count (do (let my [1 2 3]) my)) from: t}) 'r) ; [3]
((fn [my] (at (select {my: (sum v) n: 7 r: (count (do (if true (let my 5) 0) (let f (fn [] my)) (f))) from: t}) 'r)) [1 2 3]) ; [1]
```

In a keyless select, this rule applies when both outputs are direct
aggregate calls and the source has no column named `my`. After
`my: (sum v)`, both `(count 'my)` and `(count (quote my))` count the rows
that pass `where:`, even beside `n: 7` or `n: (reverse v)`.
`(first (eval 'my))` and `(first (eval (quote my)))` return the symbol
`my` of type `sym` on nonempty input, even with a local named `my`.
To aggregate the earlier sum, use the unquoted name, as in `(first my)`,
and rename any local `my` ([#3181](https://github.com/RayforceDB/rayforce/issues/3181)).

The aggregate may also sit inside another call. There too, `'my` in the
aggregate's argument is the symbol, as when the earlier output is renamed:
`(type (first 'my))` and `(type (first (eval 'my)))` give `sym`,
`(+ 0 (count 'my))` gives the kept rows' count, and `(+ 1 (first 'my))`
raises `type`. A quote outside every aggregate still reads the earlier
output, so `r: 'my` gives `[2100]`. Each quote is read where it sits, even
when the same output quotes the name both inside and outside an aggregate:
`(+ 'my (count 'my))` gives `[2106]`, and `(list 'my (type (first 'my)))`
gives `[2100]` and `sym` ([#3588](https://github.com/RayforceDB/rayforce/issues/3588)).

```lisp
(at (select {my: (sum v) r: (type (first 'my)) from: t}) 'r)  ; [sym]
(at (select {my: (sum v) r: (+ 0 (count 'my)) n: 7 from: t}) 'r) ; [6]
(at (select {my: (sum v) r: (+ 'my (count 'my)) from: t}) 'r) ; [2106]
(at (select {my: (sum v) r: (list 'my (type (first 'my))) from: t}) 'r) ; ([2100] sym)
```

- Current planner limitation: in arithmetic that also aggregates the
  unquoted earlier output, without an output that reads the rows, a
  quoted count still counts as one value: `(+ (first my) (count 'my))`
  gives `[2101]`, not `[2106]`. Beside `n: v` it gives `[2106]`. To count
  the kept rows there, write `(count v)` or another column.

Only projections see aliases. `where:` and `by:` are evaluated against the
source table, so `where: (> notional 100000)` raises `schema` — filter on
the expression itself, or on a nested select.

In a grouped select a later output may build on an earlier aggregate. An
alias that is one value per group — an aggregate, or an output built on one
— is read from the group result, so `nn` below is computed from the
per-group sum, and a chain of such outputs costs one column each.

In both `select` and `update`, with or without `by:`, a later output
never changes what an earlier expression reads. For example, if `my` is
defined later, `my`, `(at my 'U)` and `my.U` resolve the original column
or global just as they would without that later output
([#2799](https://github.com/RayforceDB/rayforce/issues/2799),
[#2804](https://github.com/RayforceDB/rayforce/issues/2804)). An alias
of a per-row expression (`vals: price`) is substituted where it is named,
so `m: (max vals)` is `(max price)`.

```lisp
(select {from: t by: sym notional: (sum (* price volume)) nn: (+ notional 1)})
```

A builtin over such a value is that group's direct call: `r: (substr
"abcdefgh" (max n) 3)` is, for each group, `substr` of the atom text with
that group's maximum as the start, one text per group, as `update` gives
for each of the group's rows. The same holds for every builtin given a
group's value in an argument it takes whole rather than row by row:
`substr`'s start or length, `replace`'s pattern or replacement, the needle
of `str-find` beside a text that holds no aggregate, the set of `in` and
`not-in`, the index of `at` into a text atom, and the source of `at` when
it is the group's value. Called directly, through an alias or in a lambda
written in place, each group answers as the direct call on its own values,
so `r: (in 2 (max n))` is `true` in a group whose maximum is `2`, and
`r: (at "abcdefgh" (max n))` is that group's character, and so is an `and`
or an `or` holding such a call: `r: (and (> (count n) 1) (in 2 (max n)))`
is each group's direct call, a `B8` column with no value when there is no
group, while a row-wise `and` or `or`, `(and (> n 1) (< n 5))`, gives a `B8`
vector per group and an empty list when there is none. An `and` or an `or`
that stops at an operand holding no aggregate,
`r: (and false (> (max n) 2))`, gives that boolean for every group, also a
`B8` column over no group, when each operand before it calls only builtins
that read each group's value as its own, with each helper read as its body
written in place: `(or (f true) (> (max n) 2))` with `f` the identity is
`(or true ...)`, and statements before a helper's value run once where it is
read. One value from anything else keeps the `domain` error: a recursive
helper, or an operand it reaches that reads every group's value at once, as
`(and true (> (g (max n)) 5))` does with `g` bound to `(fn [v] (sum v))`
([#2106](https://github.com/RayforceDB/rayforce/issues/2106)). That operand
is the `domain` error wherever it stands in the `and` or the `or`, after an
operand that gives one value per group too, when a group reaches it:
`(or false (> (max n) 2) (> (g (max n)) 5))` raises as `(or false (> (g (max
n)) 5) (> (max n) 2))` does, rather than spreading the one value `g` gives over every
group's values. It raises over one group, and over no group, as the operand
alone does. An operand no group reaches is not checked: one after a literal
or after operands that decided every group, as in `(or (> (max n) 0) (> (g
(max n)) 5))` where every maximum is above `0`. A name bound to `and` or `or` is
checked as they are, and a helper whose body names none of its
parameters, `(fn [v] true)`, `(fn [v] (count 'x))` or a lambda another
made, `((fn [n] (fn [v] n)) true)`, is the one value its body gives, as
the lambda written in place is
([#2136](https://github.com/RayforceDB/rayforce/issues/2136)). The rule is
`select`'s; `update` with `by:` answers each group's direct call.

A named helper given a group's value is each group's direct call too when a
builtin in it takes that value whole: `til`, `take`, `type`, `except`,
`dict`, `concat` of numbers, and the arguments listed above, such as the set
of `in`. With `h` bound to `(fn [a] (til a))`, `r: (h (count n))` is each
group's `til` of its own count, and `(fn [v] (in 4 v))` over `(max n)` is
`true` in the groups whose maximum is `4`, alone, inside a call and in an
`and` or an `or`. The helper may call others, or itself. Statements before its
value run once, as above, and an effect in the value runs for each group. The
same holds for one whose value reads no group's value, `(fn [a] 7)`,
when it is the output's value. Such an output is evaluated group by group, at
the cost of its body written in place; a helper that reads the value cell by
cell, `(fn [a] (* a 2))`, is still called once over the groups. One
past the size the planner reads (32 helpers, 64 names, 4,096 calls, 8
arguments) keeps the call over the groups
([#2111](https://github.com/RayforceDB/rayforce/issues/2111)). A helper's
free name that is also a column of the table is that column, each group's
rows of it, as the body written in the output reads it: with `U` a column
and a global, `(h (sum v))` with `h` bound to `(fn [x] (+ x U))` answers as
`(+ (sum v) U)`, where it read the global over the groups
([#2749](https://github.com/RayforceDB/rayforce/issues/2749)).

In an `update`, a literal symbol handed to a named helper is that symbol, as
the direct call hands it, even when a column has its name. With `hq` bound
to `(fn [a q] (if (== q 'x) a 0))` over a table with a column `x`,
`(update {r: (hq (sum x) 'x) from: t by: k})` gives each group's
`(hq (sum x) 'x)` in its rows, and the same holds without `by:` and under
`where:`. A lambda written in place is query text, so there `'x` reads the
column `x`, as everywhere else in the query
([#2155](https://github.com/RayforceDB/rayforce/issues/2155)). A named
helper with an effect, `(fn [a q] (if (== q 'x) (do (set z 1) a) 0))`, is
called rather than written in place, and it gets the symbol the same way
([#2517](https://github.com/RayforceDB/rayforce/issues/2517)).

A `let` in an arm of an `if` whose condition is a boolean vector binds a
lambda written in place as it binds the same lambda by its name and its
direct call. Such an `if` chooses per row, and a `let` there of a name the
body has not bound before (no parameter, capture or earlier `let` of it)
binds nothing past the `if`: the body reads the name's global after it.
With `q` bound to `[10 20]`, `(fn [x] (let r (reverse x)) (if (> x 2) (let
q x) 0) (- q (sum q)))` over `i` gives `[-20 -10]` written in place too,
in a `select` with or without `where:` or `by:`, and raises `length` in an
`update`, as its named twin does; the lambda written in place gave the
arm's `x` there. A name bound before the `if` takes the arm's value, as
it does in the direct call: an alias of the query (`w: (* 10 i)` beside
the lambda) and a `let` of a `do` the lambda is written in count as bound,
a column of the source table read after the `if` is the column. A body
that holds `eval`, `times` or a quoted `let` keeps its earlier reading,
as does one whose arms bind more than eight names by `let`. Such a lambda
made in a query and called later outside one, stored by `set` or selected
as a value, answers as its direct call: `[-20 -10]` above.

A builtin read row by row over the column, such as `deltas`, `sums`,
`fills`, `lag`, `reverse` or `asc`, given a group's value, reads the column
of every group's value: `r: (deltas (max n))` by `k` is the `deltas` of the
groups' maxima. The planner knows such a builtin by the function a name
holds, not by the name, so an alias of it, `(set dl deltas)` then
`r: (dl (max n))`, answers the same where it raised `type`, and a user
function bound to one of these names is that function, as under any other
name ([#2115](https://github.com/RayforceDB/rayforce/issues/2115)). The
same holds for the builtins of the planner's lowering tables (the
arithmetic, the comparisons, `and`, `or`, `in`, `like` and its unary builtins), in a
`where:` and in the outputs: with `ratios` bound to `count`,
`(select {r: (ratios x) from: t})` gives `count`'s answer on every route,
and a function of the user's bound to `sums` is called in `where: (> (sums
x) 3)`, where the builtin `sums` ran before
([#2140](https://github.com/RayforceDB/rayforce/issues/2140)), and so do
`within`, `substr`, `replace`, `concat`, `xbar`, `trunc`, `fill` and `as`:
with `within` bound to a function of the user's, `where: (within x [2 3])`
keeps the rows that function picks, and with `within` bound to `==`,
`(within s ['a 'b])` raises `length` over a longer column in a `where:`, an
output and an `update`, as the direct call does, where the range test ran
before ([#2157](https://github.com/RayforceDB/rayforce/issues/2157)). A
global alias of one of them other than `concat` is lowered as its own name
is, and answers as it: beside an aggregate `(GX 2 7)` with `GX` bound to
`xbar` is one value, as `(xbar 2 7)` is, where it was one value per row, and in an `if` whose other arm is a
number `substr` and `replace` so called raise `type` as the own name does.
An alias of `concat` is called by the evaluator, as before
([#2740](https://github.com/RayforceDB/rayforce/issues/2740)). A cast of
one value that reads no column, `(as 'F64 7)` or `(as 'I64 N)` with `N`
a global, is that one value by either name, as the value written there
is: `(count (as 'F64 7))` is `1` in a `where:` too, where the own name
counted the rows
([#2742](https://github.com/RayforceDB/rayforce/issues/2742)). An
aggregate of such a call through a global alias of a builtin with no
effect answers as the own name, beside a column too: `(sum (GA 'F64 7))`
with `GA` bound to `as` is `42.0` a row over six rows, as
`(sum (as 'F64 7))` and `(sum 7.0)` are, where it was `7.0`
([#2781](https://github.com/RayforceDB/rayforce/issues/2781)).

Three rules follow from an alias being one value per group. Inside an
aggregate's argument a name that is a source column is always the source
column, so `s: (sum s) mx: (max s)` takes the maximum of the rows, not of a
sum. An aggregate cannot be aggregated again, through an alias or written
out: `s: (sum price) mx: (max s)` and `mx: (max (sum price))` both raise
`domain`. An aggregate that still folds the group's rows may use one:
`mx: (max (+ price (count price)))` adds each group's count to its prices
and takes the largest. An aggregate of a value that reads no row of the
group, such as one taken from another query, `(first (first (at (select
{from: u by: k x: (reverse v)}) 'x)))`, may be combined with the group's
rows or aggregates, `(+ v …)` or `(+ (sum v) …)`, when that aggregate is
`first`, `last`, `min`, `max`, `avg`, `med`, `mode`, `all` or `any`, which
answer the same whether the value is taken once or spread over the rows,
and when its source is a collection, as the reversed `v` there is.
`sum`, `count` and the others of such a value, any of them aggregated
alone, and any aggregate whose source is one value of another query,
`(first (first N))` with `N` a column of sums, still raise `domain`. And an output may not mix a source column with a reference to an earlier
per-group alias outside an aggregate: `f: (* price n)` with `n: (count price)` raises
`domain`; write `(* (sum price) n)` or whichever aggregate is meant. So
does a helper handed such an alias whose free name is a source column: with
`h` bound to `(fn [x] (* x price))`, `(h n)` raises `domain` as
`(* n price)` written there does, where it read a global `price`, and
`(fn [x] (+ x (sum price)))` handed `n` adds each group's sum
([#2751](https://github.com/RayforceDB/rayforce/issues/2751)). A global
vector such a helper reads elementwise is read as written there too,
matched to the groups: with `h` bound to `(fn [x] (+ x U))` and `U` a
global as long as the groups, `(h n)` is `(+ n U)`, where each group read
the whole of `U`, and a vector of another length is the `length` error
([#2762](https://github.com/RayforceDB/rayforce/issues/2762)). So is a
member path of a global dict the helper reads elementwise, `my.U` with
`my` a dict holding `U`, as `U` itself
([#2775](https://github.com/RayforceDB/rayforce/issues/2775)).

The names `min` and `max` reduce only in their **one-argument** forms.
Their two-argument forms are element-wise expressions, as outside a query:
`r: (min x y)` preserves the input rows, and in a grouped select produces a
vector for each group. In contrast, `r: (min (sum x) (sum y))` compares two
per-group scalars; it is not a nested reduction. Genuine unary nesting such
as `r: (min (sum x))` still raises `domain` in a grouped select.

A literal symbol inside a select resolves to an earlier alias or a source
column of that name, in that order; one naming neither stays a constant
symbol. A symbol the query computes, or a function it
calls holds, is always the symbol, whatever the columns,
the outputs and the keys of a `by:` dict are named: with a column `q`, `(list b (first s))` pairs each `b`
with the first symbol of `s`, `q` included. The bare name `null` is the null value inside a select, update,
`where:`, `take:` or `by:` (a key expression too), as outside a query, unless
the table has a column named `null`: `(if (> v 1) v null)` keeps each row's
`v` above 1 and is null elsewhere, and `by: (if (> v 2) g null)` groups the
rows at or below 2 under a null key. A name that is neither an alias nor a
column and holds a table or a dict reads that global: `(count W)` with `W` a
table or a dict counts it. A name holding a list (a `LIST`, such as
`(list 10 20 30)`) is one whole value too, at any length, on every route:
- `r: L` gives every row, or every group, the whole list, in `select` and in
  `update` alike, as an atom fills every row;
- in an ungrouped `select`, with or without `where:`, a pure helper
  used as the entire output, such as `r: (h x)` with
  `(set h (fn [v] (if (> (sum v) V) L 0)))`, gives each row that takes
  the `L` arm the whole list, just as the inline `if` does. Here `V` is a
  source-length typed vector. The condition must be a direct comparison
  producing a boolean vector, and the list name must be the entire arm.
  This does not extend to conditions wrapped in `not`, `and` or `or`, or to
  arms such as `(+ 0 L)`. Direct calls on a vector, `(first (h x))`,
  grouped `select` and ungrouped `update` still raise `type` in this example.
  To reduce the list cells, project them first.
  A name holding a dict is read the same way in this position: with
  `(set h (fn [v] (if (> v V) D 0)))`, `r: (h x)` gives each row that takes
  the `D` arm the whole dict, whatever its length, as the inline `if`
  does. It used to raise `type`; to keep that check, test the output for
  `DICT` cells, or pass a typed vector for elementwise choices;
- an aggregate sees the whole list, so `(count L)` is the list's length in
  every group;
- `where: L` is the `type` error any value that is no mask gives, and
  `where: (first L)` filters by the mask `L` holds;
- `by: L` is the `schema` error a table or a dict there gives (`update`:
  `domain`), since a whole value is no key.

For `first` and `last` of an `if` that chooses between a column and a
`do` independent of the rows, the `do` runs once when chosen. If it returns
a typed vector as long as the input before `where:`, the reducer reads the
kept rows of that vector. A list remains one whole value, even at that
length. This applies to in-memory and parted tables alike.

In `update`, a whole list into a typed column, or a new column of it under
`where:`, is the `type` error any `LIST` value gives there; a new column of
it under `by:` holds the whole list in every row, as without `by:`. A name
holding a vector is read differently: a vector as long as the table is a
column, sliced per group with `by:` or filtered with `where:`
([Aggregate sources](#aggregate-sources)). An `update` accepts only one
of those clauses at a time. A vector is one value per row of
one type, so it lines up with the rows; a list holds arbitrary values (a
cell may itself be a vector), so it is never taken to be rows. To read a
list's elements as a column, make it a vector first, e.g. `(as 'I64 L)`. An
arm of an `if` with a condition per row is read the same way: a written vector
arm (a literal or a name holding a vector) as long as neither one row nor the
rows raises `length` when a row takes it, so
`(select {n: (if (> v 1) [1 2] 0) from: T})` over a five-row `T` raises
rather than returning two rows, while an arm no row takes plays no part
([conditionals](../language/control-flow.md#conditionals-if)). An arm that
calls `raise` gives no value, so it counts as neither a value nor a type:
beside it a vector as long as the table, in an arm built from columns,
literals, globals and elementwise builtins, is still read as the rows, in a
`select` and an `update` alike, nested `if`s included. With `w` = `[1 2 3]`,
`v` = `[1 2 3]` and `N` = `4`, `(if (> w 9) (raise "x") (+ v N))` gives
`[5 6 7]`, as `(if (> w 9) 0 (+ v N))` does; a row that takes the arm raises
`domain` `"x"`, and an arm no row takes is never run. Until 2026-12 each row
read `v` whole, and the column was three `[5 6 7]` lists; with the condition
`(> v 9)` the `select` raised the arm no row takes. A `raise` rebound to a
function of your own is an ordinary call, and an `if` whose arms all raise
answers as before. A `raise` whose message reads a column raises the
message of the row that took it; in an `update` such an `if` keeps its
earlier reading, each row then reading a vector arm whole
([#3619](https://github.com/RayforceDB/rayforce/issues/3619)). When the
condition is one value and the arm it takes is one value, an arm it does
not take plays no part either if that arm is built only from literals,
globals and elementwise builtins over them, written in the query or in a
helper, such as `[10 20 30]`, a name holding a vector or
`(+ [10 20 30] 1)`: the `if` is the one value whatever that vector's
length. Without a `where:`, over two rows
`(if (== (sum i) 99) [10 20 30] 0)` is `[0]`, as with `10` in place of the
vector, standing alone or through a helper; beside `a: i` the `0` is on
every row, beside `s: (sum i)` the select stays one row, and `update` puts
the `0` on every row. Under a `where:` the output standing alone is still
the one value, `[0]`, whatever rows the `where:` keeps, while beside a
column it is on each row the `where:` keeps, `[0]` beside the kept `a`
`[3]` under `(> i 1)`, and an `update` with `where:` writes it to the kept
rows only, `[0Nl 0]` for a new column. Before, the untaken vector's length
set the number of results (`[0 0 0]`), beside a column it was the ragged
error and under a `where:` or in `update` the `length` error. An arm too
large to read through, more than 256 plan nodes, such as `[10 20 30]`
inside 128 nested `(+ 1 ...)` calls, keeps that old shape everywhere:
`[0 0 0]` standing alone, the ragged error beside a column and the
`length` error under a `where:` (127 nested calls give `[0]`). An arm with
a reduction in it, such as `(+ (sum [1 2]) [1 2 3])`, is not covered by
this rule either, and its shape depends on where it is written. Standing
alone without a `where:` it is still `[0 0 0]`, and in `update`, with or
without a `where:`, still the `length` error. Written in the query, beside
a column or under a `where:` it is now the one value too, `[0 0]` beside
`a: i`, `[0]` under `(> i 1)` and `[0]` beside the kept `a` `[3]`, where
each was an error before; written in a helper, named, a lambda written in
place or one of no parameter, it still raises beside a column without a
`where:`, the ragged error, while under a keyless `where:` it is read over
the kept rows as the `if` written in the query is, `[0]` standing alone and
beside the kept `a` `[3]`
([#3154](https://github.com/RayforceDB/rayforce/issues/3154)). An arm not taken
that reads a column, such as `i` or `(+ i 1)`, still gives one value per
row, and a taken vector is the answer as before
([#3163](https://github.com/RayforceDB/rayforce/issues/3163)). Under a
keyless `where:`, an `if` whose conditions are one value and whose arms read
no row is read over the kept rows: its arm taken is whole
([An `if` whose arms read no row](#an-if-whose-arms-read-no-row)). Inside a nested select, a column of its own table, and
within its outputs its own outputs, are its own, even when the outer table
has a column of that name (its table given by name, as a parameter or a
`let`, or as an expression of builtins): in `(count (at (select {from: u by: k x: (sum v)}) 'x))` over a table
that also has a `v`, the nested `v` is `u`'s, and the count is of the nested
result, the same in every group. A name only the outer table has is the
outer column there, and so is a name in its `where:` that only one of its
outputs has.  Arithmetic on a symbol — a literal or a symbol column — is a `type`
error inside a select, as it is outside, and so is arithmetic on a string,
whatever symbols are interned ([#2085](https://github.com/RayforceDB/rayforce/issues/2085)).
In an `if` arm it raises when a row takes the arm, as the direct call does;
an arm no row takes raises nothing ([#2110](https://github.com/RayforceDB/rayforce/issues/2110)).

Equality (`==`) and inequality (`!=`) between a non-null symbol and a
non-null numeric or boolean value also raise `type`, rather than comparing
internal symbol IDs. Those IDs are not numeric values and can differ
between in-memory and file-backed symbol domains. Null operands retain the
ordinary comparison builtin's value-sensitive null rules; this is not a
blanket error based only on declared column types.

To use a symbol that is also a column name as a constant, write it as
`(quote name)` or pass it in through a variable.  `enlist` does not escape it:
its argument resolves first, so `(enlist 'price)` enlists the `price` column.
Where the name is no column of the from-table and no output, there is nothing
to escape, but the two spellings can still differ: `(enlist (quote zz))` gives
a one-symbol list on each row where `(enlist 'zz)` gives `zz`, and over a table
with no rows `(quote zz)` can come out a `LIST` where `'zz` keeps `SYM`.  Write
`'zz` there.

```lisp
(set t (table [sym price] (list [AAPL GOOG price] [10 20 30])))
(select {from: t x: (== sym 'price)})          ; error: type, compares SYM with the I64 column
(select {from: t x: (== sym (quote price))})   ; x: [false false true]
```

`(quote name)` uses the current binding of `quote`, including in helpers
that a query inlines. With `abc` set to `4`, after `(set quote neg)` a
projection such as `r: (first (quote abc))` gives `[-4]` where it used to give
`[abc]` ([#3374](https://github.com/RayforceDB/rayforce/issues/3374)).
A helper `Q` that is `(fn [] (quote abc))` answers as `(fn [] (neg abc))`
does: beside `k: 7`, `r: (first (Q))` is one row `[-4]` (`[0Nl]` with no
kept rows).
To keep the symbol while `quote` is rebound, write `'abc`. If a column named
`abc` would hide it, write `(set s 'abc)` outside the query and use
`r: (first s)`. A helper that returns a global symbol still returns that symbol.

Rebinding `quote` does not change how a query filters a global vector in
an inlined helper ([#3410](https://github.com/RayforceDB/rayforce/issues/3410)).
With `v` equal to `[1 2 3 4]`, `A` set to `[10 20 30 40]` and `NA` defined
as `(fn [] (neg A))`, `where: (> v 1)` leaves three values for
`r: (count (NA))`. The result is `[3]` even beside `k: 7`. To count the
whole vector, compute `(set n (count (NA)))` before the query and use
`r: n` to repeat that count on each kept row.

The same holds for a global that an earlier output sets to such a vector
while the query runs: in a select with `where:` and no `by:`, a later output
that reads the global, written in the output or through a helper, reads it
at the rows `where:` keeps, as if the vector had been bound before the query
([#3574](https://github.com/RayforceDB/rayforce/issues/3574)). With `S4` the
table `x` `[1 2 3 4]`, `fk4` a helper that sets `V` to `[1 9 1 9]` and
returns true, and `h` `(fn [v] (if (> (sum v) V) 1 0))`,
`(select {a: (if (fk4 x) 7 0) r: (h x) from: S4 where: (!= x 2)})` gives
three rows, `r` `[1 1 0]`, also when `V` is `4` before the query. Before, it
gave four rows. This applies where the output reads the vector row by row,
elementwise as in `(+ x V)`, and in an aggregate over such a read, as
`(max (+ x V))`. Read whole, as `(at V 3)`, `(map f V)` or `(reverse V)`,
it is the whole vector, as when bound before the query. A `where:` that
keeps no row still gives no row.

Some reads still see the value `V` had before the query. An output written
before the one that sets `V` reads the value `V` had when it ran. An output
that sets `V` itself reads it as written. When the plan already worked out
part of an output before `V` was rebound, as an aggregate of `V` alone such
as `(sum V)`, `(first V)` or `(count V)`, no read of that output moves to the
kept rows, and it gives the answer it gave before: the aggregate keeps the
result it had then, and the output's other reads of a rebound global take
the whole vector. With `V` `4` before the query, `r: (+ x (- V (sum V)))`
reads `(sum V)` as `12`, `4` on each of the three kept rows, and `V` as the
whole `[1 9 1 9]`. This holds also when the aggregate is of another global
that an earlier output rebinds, as `(sum W)` in `r: (+ V (sum W))`. An
earlier output named `V`, as in
`{V: (if (fk4 x) 7 0) r: (+ x V)}`, is that output's column, not the
global.

### Whole-column projections

A projection may be a whole-column verb — `distinct`, `asc`, `desc`,
`reverse`, `rotate`, `iasc`, `idesc`, `rank`, `where`, or `take` and `drop` by a
count that reads no row — applied to a column. Unlike a
per-row computed expression, these consume the entire column and return a vector, so the
result's row count can differ from the source table (`distinct` in particular
collapses duplicates, `where` keeps the positions of the true rows):

```lisp
(select {price: (distinct price) from: t})
; price
; -----
;   150
;   280
;   420

(select {price: (asc price) from: t})   ; ascending column
```

In a select without `by:`, such a verb beside an aggregate of the rows is
applied to the whole (kept) column as well, as the direct call and `update`
apply it: `(+ (reverse x) (sum x))` adds the sum to the reversed column, and
a set written with `list` beside an aggregate, `(in x (list w (sum x)))`,
tests `x` against the two items of that list, the column `w` and the sum,
not each row's pair of `w`'s cell and the sum. Before, such an output ran
one row at a time with the aggregate folded first, so the verb saw one cell
and the column kept its order
([#2710](https://github.com/RayforceDB/rayforce/issues/2710)).

`rotate` turns the whole (kept) column by its count, as the direct call,
`update` and `by:` do: `(select {r: (rotate x 1) from: t})` moves the first
row's value to the end, and on a column of strings or of lists the column
turns, not each cell's characters or items. Before, rotate was called on
each row's cell, so it raised `type` on a column of numbers or symbols and
rotated each string or list on its own
([#2715](https://github.com/RayforceDB/rayforce/issues/2715)). A count read
from a column, `(rotate s n)`, raises `type` as the direct call does, where
each row's cell was rotated by that row's count. A written vector,
`(rotate [1 2 3] 1)`, is rotated once and given whole, as `(reverse [1 2 3])`
is, where each row repeated it.
`take` and `drop` of a column take from the whole (kept) column in the same
way, alone, beside an aggregate, beside a column and under `where:`:
`(take x 3)` is the column's first three values and `(drop x 2)` the
column past its first two, as the direct call and `update` give them, and
beside an output that reads the rows a result of another length is the
`length` error. Before, each row took from its own cell, so `(take x 3)`
gave each cell three times and `(drop x 2)` raised `type`
([#2722](https://github.com/RayforceDB/rayforce/issues/2722)). Over no kept
rows, `drop` gives no row and `take` gives none, as before; under `by:`
each group takes from its own rows.

The verb is the builtin the name holds, whatever it is spelled: a global
alias `(set rv reverse)`, a lambda parameter or a `let` holding `reverse`
reverses the column as `(reverse price)` does, and a name holding any other
function keeps its row-by-row call (#1810). The special forms `if`, `do`,
`try`, `fn`, `quote`, `and` and `or` are judged the same way: a global bound to
one, `(set myif if)`, is that form in every clause and in every helper the
query calls, so a helper whose value is `(myif c a b)` is written in place as
the helper with `(if c a b)` is, and `(mydo s v)` in an output runs `s` once.
A parameter, a `let`, a local of the caller or a column named like the global
hides it, in the whole query: a `(fn [myif] ...)` in one output leaves
`(myif c a b)` in every other clause as written, while another alias is still
its form. A global bound to `let` binds nothing, as outside a query
([#2148](https://github.com/RayforceDB/rayforce/issues/2148)).
A `let` or a parameter around the query that holds `if`, `and` or `or` is
that form in the query's own clauses and in a lambda written there, as a
global bound to it is, unless the query binds the name again or a column
has it. With `G` bound by a `let` to `if`, `((fn [x] (G (> (sum x) 5) 7 x)) i)`
over the column `[3 1 4 1]` is `7` in every row, as with `if` itself and as
the direct call's `7`; before, it ran row by row and gave the column. A named
helper's free name is still the global
([#2513](https://github.com/RayforceDB/rayforce/issues/2513)).

`reverse`, `asc` and `desc` of one value give the value itself, as the
direct call does, and the output answers as that value written alone: a
constant such as `(reverse 5)` or `(asc (at [5 6] 0))` is `5` in every row,
alone, beside a column, in `update` and under `by:`, and an aggregate's
value such as `(reverse (sum v))` is one row alone and spread beside a row
output, as `(sum v)` is
([#2117](https://github.com/RayforceDB/rayforce/issues/2117)). Under
`by:` each group's value is that group's, in the groups' order:
`(reverse (sum v))`, `(desc (sum v))` and `(asc (sum v))` answer as
`(sum v)` does, through an alias, inside arithmetic and in a helper whose
body reverses or sorts a value read from its argument, where they
reordered the groups' values or raised
([#2150](https://github.com/RayforceDB/rayforce/issues/2150)). Only a
value an aggregate gives is taken per group: in
`(+ (sum v) (reverse [10 20]))` the vector is matched to the groups, as
a vector beside an aggregate is, and so is a vector beside the reordered
value or inside the reordering call, so `(+ (reverse (sum v)) [10 20])`
and `(reverse (+ (sum v) [10 20]))` are `(+ (sum v) [10 20])`, a
`length` error over three groups as that is. A value each group reads
whole, such as `(til 2)`, is reordered as each group's direct call
reorders it: `(reverse (+ (sum v) (til 2)))` reverses each group's
vector. A helper whose verb reads a
value made of its argument runs once per group, its effects included, and
answers each group's direct call, so it raises where that raises. So does
one that reaches the verb any other way, given the group's value: through a
`let`, a parameter, a list, `eval`, a `try` handler or a global it has just
set, `(fn [x] (let r reverse) (r x))` and `(ap reverse (sum v))` with `ap`
bound to `(fn [f x] (f x))` among them, where they reordered the groups'
values ([#2261](https://github.com/RayforceDB/rayforce/issues/2261)). A
column named like the helper's own local does not reach into its body, so
it answers so beside such a column too. A
helper that hands an elementwise builtin a vector of its own (a literal or a
global) beside the group's value answers as its body written in the output:
the vector is matched to the groups, and the verb gives each group's value.
Over groups 300, 100 and 200 `(fn [x] (reverse (+ x [10 20 30])))` gives
`[310 120 230]`, as the same calls written in the output do, and a vector of
another length is the `length` error, as written
([#2150](https://github.com/RayforceDB/rayforce/issues/2150)). The planner
writes such a helper in place, its free names the globals they name, so a
column of the same name does not capture one. Pure multi-statement
`let`-sequence helpers in numeric code are also inlined and lowered as bulk
expressions; callers who want per-row results from a length-changing expression
should write `(map F v)`. A helper the planner still does not inline keeps its
route, as before: read once over the groups — those using order- or
shape-dependent verbs, comparisons in `let` initializers, non-`let` statements,
an `if`, a `try`, a cast or an effect in a `do`, one called beside a `let` of a
name its body reads, and one whose collection a builtin makes, which a group
reads whole as written, `(fn [x] (+ (asc x) (til 3)))` and
`(fn [x] (+ (asc x) (at [10 20] 0)))`, which gives `[110 210 310]`; and a
closure in a projection is each group's direct call
([#2202](https://github.com/RayforceDB/rayforce/issues/2202)).

A `where:` clause is applied first, so the verb only sees the surviving rows.
The positions `where` returns count those rows, not the table's:

```lisp
(select {price: (distinct price) from: t where: (> volume 400)})

(set m (table [k v] (list [1 1 2 2 2] [10 20 30 40 50])))
(select {w: (where (> v 20)) from: m where: (> k 1)})
; w
; -
; 0
; 1
; 2

(set g (table [k v] (list [1 1 2 2 2] [10 20 40 30 50])))
(select {i: (iasc v) from: g where: (> k 1)})   ; i: [1 0 2]
```

Under `by:` the verb sees each group's surviving rows, as an aggregate does:
its grades and ranks count within the group. The same holds for `rotate`
and `xrank`, for a verb under an element-wise call (`(+ 1 (rank v))`), and
for one inside an aggregate's argument (`(sum (rank v))`, `(sum (asc v))`):

```lisp
(at (select {r: (rank v) from: g by: k}) 'r)        ; [[0 1] [1 0 2]]
(at (select {r: (sum (rank v)) from: g by: k}) 'r)  ; [1 3]
```

`map` or `pmap` of one collection that is a column, or element-wise calls
over columns (`(map f price)`, `(map f (+ price 1))`), reads the column
whole too. The function is called on each value, as outside a query and as
`update` gives it, and the call gives one value per row: the rows `where:`
keeps under a `where:`, and the table's rows beside another output, under a
call or inside an aggregate. A row of a column of numbers, symbols, times
or strings holds an atom, which `map` refuses, so before
[#2103](https://github.com/RayforceDB/rayforce/issues/2103) the select
raised `type`. Under `by:` each group's rows are mapped, as before. A LIST
column, whose row holds a collection, a direct projection such as
`(map + v w)`, and a source that is no element-wise call, such as a cast
(`(map f (as 'F64 v))`), are still read row by row:

```lisp
(set m (table [k v] (list [1 1 2] [10 20 30])))
(at (select {r: (map (fn [y] (+ y 1)) v) from: m}) 'r)              ; [11 21 31]
(at (select {r: (map (fn [y] (+ y 1)) v) from: m where: (> k 1)}) 'r)  ; [31]
```

In a keyless aggregate of `(map f a b)`, `(pmap f a b)` or
`(map-right f a b)` whose arguments read the rows, the call runs once over
the rows kept, as outside a select and as beside another output: `f` is
evaluated first, then `a`, then `b`, and an error stops it there, so
`(map (raise "fn") (raise "arg") w)` raises `"fn"`. Each call to `f` gets
the whole retained value of `a` and one successive value of `b`, even when
`where:` keeps just one row; `(map-left f a b)` passes the whole retained
`b` with each value of `a`. The arguments are read as beside another
output: a column such as `v`, an expression over columns such as
`(neg w)`, and a `(count 'ab)` that counts the rows kept. A written vector
an element-wise call takes as an operand, `[1 2 3 4]` in `(+ v [1 2 3 4])`
or in `(reverse (+ v [1 2 3 4]))`, meets the rows before `where:` keeps
them when it is as long as the table, and the rows kept otherwise, so
`(+ w [1 2])` works when `where:` keeps two rows. A vector that is the
argument itself, `(map f [1 2 3 4] w)`, or an operand of another call,
`(reverse [1 2 3 4])`, is passed whole. A table-length vector that is
itself an arm of an `if` with a one-value condition, as in
`(map f v (if (> K 2) [10 20 30 40] w))`, is that arm's value and is cut to
the rows kept: under `where: (> w 20)` `f` is called twice, and not at all
when `where:` keeps no row. An argument holding an aggregate
keeps the dispatch it had before: with `E2` adding its arguments,
`(sum (map E2 v (sum w)))` is `[110]` in four calls alone and `[410]` in
one call beside `k: 7`, and `(sum (map E2 (sum v) w))` is `[110]` alone
and `[140]` beside `k: 7`, in four calls each.

What the aggregate gives depends on what `f` returns. When the operand
iterated over (`b`, or `a` for `map-left`) is an atom, `(map f v 5)` is one
call and the aggregate reads that call's result. With `C` returning
`(count x)` and having effects, `(count (map C v 5))` as the only output
was `[4]` in four calls and is `[1]` in one, the count of the one atom
result; when `f` adds its arguments, `(sum (map f v 5))` is `[30]`,
`(first ...)` `[6]` and `(count ...)` `[4]`, the sum, first value and
length of the one vector result.
Otherwise `count` gives the number of calls, the length of `b`:
`(count (map f v (take w 2)))` is `[2]`. When each call returns a vector,
`sum`, `avg`, `min`, `max`, `prod` and `med` raise `type` ("sum: list
elements must be numeric atoms, got I64 vector"), and `first` and `last`
give the first or last vector as a one-cell list (`(list [41 42 43 44])`).
For pairwise calls use `apply`; for one call per row with a fixed operand,
map a one-argument lambda:

```lisp
(set t (table [v w] (list [1 2 3 4] [40 10 30 20])))
(set C (fn [x y] (count x)))
(at (select {r: (sum (map C v w)) from: t}) 'r)                  ; [16]
(at (select {r: (sum (map C v w)) from: t where: (> w 20)}) 'r)  ; [4]
(at (select {r: (sum (apply + v w)) from: t}) 'r)                ; [110]
(at (select {r: (sum (map (fn [x] (+ x 5)) v)) from: t}) 'r)     ; [30]
```

Only the written arguments are classified. When each argument is a lambda
written in place around a column, as in
`(map f ((fn [x] x) v) ((fn [x] x) w))`, the call is not recognized and,
as the only output, is still read row by row when `f` has effects; a named
helper that is inlined, `(map f (I v) (I w))` with `I` returning its
argument, is read as `(map f v w)`.

A verb inside a running function's argument runs with that function, over
the whole table (see [running functions](#running-functions-under-where)):
`(sums (rank v))` by `k` takes each group's rows of the running sum of the
whole table's ranks, not the running sum of each group's ranks.

Without `by:` the verb also reads the whole column when it sits under a call
(`(+ 1 (reverse v))`) or is the last form of a `do`, as it does in `update` and
under `by:`. Pure named multi-statement `let`-sequence helpers in numeric code
(without order- or shape-dependent verbs, immediately invoked lambda heads, or
comparisons in `let` initializers) are now inlined and lowered as bulk
expressions, matching single-expression helpers. In this example, `F` now
adds `[2 3 4]` to `[1 2]`, which raises `length`. To get the former per-row
results, write `(map F v)`.

```lisp
(set t (table [v] (enlist [1 2 3])))
(set F (fn [x] (let y (+ x 1)) (+ y [1 2])))

(select {r: (F v) from: t})
; error: length

(at (select {r: (map F v) from: t}) 'r)
; ([3 4] [4 5] [5 6])
```

Inline multi-statement lambda literals still run per row. A helper the
planner does not inline (one
using order- or shape-dependent verbs such as
`(fn [x] (let y 1) (reverse x))`, comparisons in `let` initializers, effects,
or a closure in a projection — named or written in place as a lambda literal) is
called with the column, not a row, when its body applies a
whole-column verb to its argument: to a parameter, or to a value the body
derives from one through `let`s and calls (the latest `let` of a name decides,
so a parameter rebound to a constant no longer counts, nor does a name rebound
inside an `if` arm or another argument; a `let` among the forms of a `do`
reaches the forms after it in that `do`, but not past a `do` nested in it, where
that `let` ends). So it is when the body
applies the verb to a source column it reads by its own name, a free name that
no parameter or `let` of the body hides: `(fn [z] (let y 1) (reverse b))` is
called once, as `(reverse b)` written in place, whatever it is given
([#2047](https://github.com/RayforceDB/rayforce/issues/2047)). The verb may
stand at the top of a statement, under a call, in a `let`'s value, in a `do`'s
last form, in an arm of an `if` whose tests read no row (a parameter given a
constant, as a recursion's count is), or in a lambda the body calls: a helper
by name or alias, a lambda passed in as an argument, one bound by a `let` of
the body, or one `map` and its kin, `apply` or the folds call. That holds as
well for a lambda written in the query and run by a helper, by `map`, a fold
or a scan, or as the head of the call: `(callf (fn [q] (sum q)) h)` and
`((fn [z] (let q 1) (sum h)) 0)` run once, as outside a query. In a `select`
projection such a helper receives the whole column (the rows `where:` keeps),
as it does in `update` and under `by:`, so it gives what the verb written in
place gives; an effect in it happens once, not once per row. Otherwise a
helper the planner does not inline (one using order- or shape-dependent verbs,
comparisons in `let` initializers, effects, or a closure in a projection) keeps
its per-row call, and a verb in it sees one cell: a
verb only reached through an `if` arm whose test reads a row, a verb applied
to a constant or a global (`(fn [x] (let k (reverse [1 2])) (+ x (count k)))`
adds 2 to each row's cell), a verb passed in as an argument, a lambda taken
out of a container or otherwise computed inside the body, a column read
through `eval`, and a lambda bound by a `let` in the
projection and then called, `(do (let h (fn [x] (let y 1) (reverse x))) (h b))`
([#1654](https://github.com/RayforceDB/rayforce/issues/1654)).

The query reads an output for such a verb, or an `if` whose condition holds
one, 64 levels deep. Past that, a `select` whose output could read a column
whole there (a whole-column verb, a lookup, `take`, `drop`, `substr`, a
helper call, a `let`, a lambda run by `map` and its kin) raises
`limit: select: expression nested too deep to plan (more than 64 levels)`,
not an answer row by row; an `update`, which reads the whole columns
otherwise, raises it for such an `if`, grouped by `by:` too. Under 63
wrappers, `(+ 0 (+ 0 .. (if (> (reverse n) 2) 1 0)))` is refused, where 62
answer as the direct call. Under `by:`, a `select` reads each group whole
past that depth as well. An output past that depth that reads no column
whole (elementwise calls, the query's own aggregates, an `if` whose
condition reads only each row's own cell, an arm of an `if`) keeps its
answer, however wide, up to 65,536 forms past that depth; more than that
raises the same `limit`. A limit the evaluator raises on the way, such as
`scopes: nested deeper than 64`, stays the answer. Only a query with no
effect is refused so: one whose text or helpers write (an `insert`, a
`set`, ...) keeps the reading it had, since a `do` in it may already have
run, and a helper's body read past the depth keeps its per-row call
([#2858](https://github.com/RayforceDB/rayforce/issues/2858)).

An `if` whose condition holds such a verb below its head, `(if (> (reverse
n) 1) a b)`, reads the condition once over the whole column (the rows
`where:` keeps, each group's rows under `by:`), as the direct call does, and
chooses per element of that value. An effect in one of its arms runs once,
not once per row, and only when a row the query keeps takes the arm. An arm
no kept row takes is not run, its effect included, and over no rows neither
arm is: the column is then typed by an arm without an effect. With `T` a
table with `n` `[1 2 3]` and `k` `[1 1 2]`, `(update {r: (+ n (if (> (reverse
n) 1) (do (set c (+ c 1)) 1) (do (set d (+ d 1)) 0))) from: T})` gives `[2 3
3]` and adds 1 to `c` and to `d`, as `select` and the direct call do, where
it read the `if` row by row and gave `[1 3 4]`. With `(> (reverse n) 0)` no
row takes the else arm, so `d` is unchanged, where the `select` ran it once.
Under `by: k` each group that takes an arm runs it once: `[11 2 13]` with the
arms giving `10` and `0`, `c` up 2 and `d` up 1. An `update` under `where:`
reads the verb over the whole table, as without the effect, and runs only
an arm a row it keeps takes. An `if` inside such an arm chooses among the
rows that take that arm, whether its own condition reads each row's cell or
the whole column, and runs its arm once when one of them takes it: `(if (>
(reverse n) 1) (if (> n 1) (do (set c (+ c 1)) 1) 0) 5)` gives `[0 1 5]` and
adds 1 to `c` in both verbs, where the `update` gave `[5 1 1]` and added 2.
With `(> n 2)` as the inner condition only the third row would take the
inner arm, and the outer `if` sends that row to its else arm, so `c` is
unchanged. Under a call that moves or combines rows the inner `if` is read
for all rows, since a row that takes the arm may show another row's value:
`(if (> (reverse n) 1) (reverse (if (> n 2) (do (set c (+ c 1)) 1) 0)) 5)`
gives `[1 0 5]` and adds 1 to `c`. An effect in the inner condition runs the
same way, once when a row that takes the outer arm reaches it and not at all
when none does: `(if (> (reverse n) 1) (if (do (set c (+ c 1)) (> n 1)) 1 0)
5)` gives `[0 1 5]` and adds 1 to `c` in both verbs, where the `update` gave
`[5 1 1]` and added 2, and with `(> (reverse n) 9)`, or over no rows, `c` is
unchanged, where the `select` added 1
([#3643](https://github.com/RayforceDB/rayforce/issues/3643)). An effect in
the outer `if`'s own condition keeps the reading it had. A call that raises
`length` over such an `if` has run its effect once. Over an empty table, or
a `where:` that keeps no row, neither arm runs, also when the condition is one value, `(> (reverse V) 1)` with `V`
`[3]`, and
`(update {r: (if (> (reverse n) 1) (do (set c 1) (* f 3.0)) (+ f 1.0)) from:
E})` is an empty `F64` column. When every arm has an effect and no row takes
either, nothing gives the value a type: it is a null `I64`, written to no row.
A helper kept as a call because of earlier statements or effects can still
test the whole column. See [aggregate helper conditions](#aggregate-helper-conditions).

The direct call evaluates both arms over a vector condition, so outside a
query their effects happen whatever the condition holds
([control flow](../language/control-flow.md)).

In a `select` without `by:`, a helper in an `if`'s condition reads what the
condition written in its place reads, also when an arm has an effect. With
`f` bound to `(fn [v] (> (count v) 1))` and `x` `[1 2 3 4]`, `(if (f x) (do
(set n (+ n 1)) x) 0)` gives `[1 2 3 4]` and adds 1 to `n`, as `(if (> (count
x) 1) ...)` does, and `[1 3 4]` under `where: (!= x 2)`; an arm the condition
does not take is not run. A condition that tests each row, `(fn [v] (> v (avg
v)))`, still does, and runs the arm once per row that takes it. Before, the
helper was called with each row's cell: an aggregate in it saw one value, so
such an output came back `[0 0 0 0]` with the arm not run, or ran an untaken
arm once per row. A query that relied on the test of each cell writes it
without the aggregate, `(> v 3)` for `(> (max v) 3)`. A condition that has an
effect itself, one whose helper has statements before its value, and one
whose helper a clause of the query may rebind (a `set` of its name, or an
`eval`) keep the call as written
([#3166](https://github.com/RayforceDB/rayforce/issues/3166)).

A lookup of the rows counts as such a verb. In the body, an `in` or a
`not-in` whose needle and set both hold the rows the helper is given
(through `let`s and calls, as above) or a source column it reads by name,
`(fn [a b] (let y b) (in a y))`, and a `find` whose list does, are read
whole by the direct call, so the helper is called with the columns (the
rows `where:` keeps), as `update` calls it, not once per row with one cell
of the set; a body that
goes on to a running function, `(fn [a b] (let m (in a b)) (* m (deltas a)))`,
then runs it over the column too, where it raised `type`. In the query's own
expression a `find` whose list reads a column, `(find w x)`, `(find x w)`
or `(find w 3.0)`, answers as the direct call over the (kept) columns,
alone, under a call and beside a helper, where it raised `type`; one
index, of an atom needle, is spread over the rows as `update` writes it.
An aggregate of the rows in such an output, in the needle,
`(find w (sum x))`, in the list or around the `find`,
`(+ (sum x) (find w x))`, is the direct call's too: over the whole column, or the rows `where:` keeps
([#2708](https://github.com/RayforceDB/rayforce/issues/2708)). So does an `in` or a `not-in` of a
column in a column beside such a helper, `(+ (in x w) (h x))`. A set or a
list that holds no row, `(find [1.0 3.0] x)` or a constant the helper is
given, is looked up row by row as before, as is a membership of a needle
that holds no row in the body (an atom the helper is given), and one only
reached through an `if` arm whose test reads a row. A set or a list the
query writes with `list` or `enlist`, `(in x (list w 9.0))` or
`(find (list w x) x)`, and a LIST column as `find`'s list, `(find L n)`,
are taken whole, as the direct call takes them, not one collection a row
([#2707](https://github.com/RayforceDB/rayforce/issues/2707)). A `list` a helper's body builds is the helper's
value, read whole as the direct call reads it, however the helper is
spelled, and an `in` or a `not-in` with a LIST column operand,
`(in L (list n 9))`, is the bare `in` over the whole columns, as for any
other set. Under `by:` each group answers as before.

The same holds for an aggregate: a helper the planner does not inline whose
body applies an aggregate to its argument, by the same rule, means what its
body written inline means. In a keyless select it is evaluated once over the
whole column (the rows `where:` keeps), so `(fn [x] (let q 1) (sum x))` gives
one value, one row alone and spread beside a row output as an inline `(sum h)`
is, and a body that keeps the rows, `(fn [x] (let q 1) (- x (avg x)))`, gives
the column `(- h (avg h))` gives; under `by:` it gives each group's value, and
in `update` the value written to every row. Inside such a body called from a
query, `first` and `last` of a value of the query's rows skip nulls, as the
query's own do, so `(fn [x] (let q 1) (first x))` gives the first non-null
cell on every route. An aggregate over a source column the body reads by its
own name counts the same way, `(fn [z] (let q 1) (sum h))` giving one value
as `(sum h)` does, reached on the same paths as a whole-column verb
([#2047](https://github.com/RayforceDB/rayforce/issues/2047)). An aggregate
whose one value is a collection, `top` or `bot`, is one cell holding it, as
written inline: over the `h` of the example below,
`(fn [x] (let q 1) (top x 2))` gives `(list [6 5])`, spread beside a row
output, whether the helper is given the column or reads it by name;
a builtin that calls a lambda once, `apply` over two atoms, `map` or `pmap`
over a value and an atom, `map-left` over an atom on the left or `map-right`
over one on the right, gives what that call gives, and a fold its last
call's value, one value when that is; over collections `map` and its kin,
the scans and `prior` give one value per element, a list read as rows.
Where planning cannot tell an atom from a collection, an operand that is a
parameter or a `let` given a constant, the helper keeps the per-row call. A
name a `let` binds in the arm of an `if` whose test is the same for every
row counts as the value it is given, as the direct call binds it:
`(fn [x] (if true (let q x) 0) (- q (sum q)))` over `[3 1 4 1]` gives
`[-6 -8 -5 -8]`, not `[0 0 0 0]`. A `let` in an arm the `if`'s literal tests
never take, `true` or `false` as written, binds nothing, so a name the
helper bound before the `if` keeps that binding, as in the direct call:
`(let q x) (if false (let q 5) 0)` followed by `(- q (sum q))` gives
`[-6 -8 -5 -8]`, not `[0 0 0 0]`
([#2531](https://github.com/RayforceDB/rayforce/issues/2531)). A `let` in
an arm that tests the same for every row but not literals may skip keeps
that binding as well, since the direct call keeps either one:
`(let q x) (if (> 3 1) 0 (let q 5))` followed by `(sum q)` gives `[9]`, as
the direct call's `9`, not `[3 1 4 1]`; the operands of `and` and `or` after
such tests count as their arms. Under such a test, an aggregate over a name
an arm may bind again is evaluated once, one value, even when the arm binds
it to a constant: `(let q x) (if (< 1 2) (let q 7) 0)` followed by
`(sum q)` gives `[7]`. A `let` in the arm a literal `true` test takes binds
as before: `(let q x) (if true (let q 5) 0)` followed by `(sum q)` gives
`[5 5 5 5]`, as the same body without the `if` does. When the arms bind the name
to different values, it counts as the argument's if any arm gives it that,
so the select answers as the direct call in either order of the arms:
`(fn [x] (if true (let q x) (let q 5)) (- q (sum q)))` gives
`[-6 -8 -5 -8]`, and with the arms swapped `[0 0 0 0]`
([#2509](https://github.com/RayforceDB/rayforce/issues/2509)). An
aggregate reached only through an `if` arm whose test reads a
row, one applied to a constant or a global, or passed in as an argument, and
one nested more than 64 forms deep in the body keep the per-row call
([#1673](https://github.com/RayforceDB/rayforce/issues/1673)).

An `if` over the rows given to such a helper is one value per row before the
helper is called, in a `select` and an `update` alike: with `N` a global vector
as long as the table and `A` bound to `(fn [x] (let y (+ x x)) (sum y))`,
`(A (if (> v 1) (+ v N) 0))` sums the values the rows take, those `where:` keeps
or each group's, as `(A (+ v N))` does, and an arm no row takes is not run. A
`select` with `by:` evaluates such an argument one arm per row in each group
when every condition of it compares a value of each row, such as `(> v 9)` or
`(> (+ v w) 99)`, and one of its arms is a call of `raise`:
`(A (if (> v 9) (raise "x") v))` by `k` gives each group's sum where no row has
`v` above 9, and raises `x` where a row does; of two raising arms rows take,
the earlier in the chain raises. Any other `if` argument, one with a condition
that may be one value such as `(> (count v) 200)` or
`(and (> (count v) 200) (> (max v) 0))` among them, is evaluated over each
group's rows whole, so an arm no row takes still sets the arms' common numeric
type, `(A (if (< v 0) (+ v 0.5) v))` summing floats
([#3620](https://github.com/RayforceDB/rayforce/issues/3620)). An
`update` called the helper once per row, reading `N` whole in each. In an
`update` with an effect, or with an arm that is itself a whole vector in each
row, `(reverse N)`, the helper is still called per row
([#3079](https://github.com/RayforceDB/rayforce/issues/3079)).

In such an `update` with an effect, a global vector as long as the table that
the expression reads only elementwise is each row's own value of it, and a
call of a known pure global helper that reads its argument only elementwise
is read as its body written in place: with `h` bound to
`(fn [x] (let y (+ x x)) (if (> y 1) y x))`,
`(if (> v 0) (do (set c (+ c 1)) (h (+ v N))) 0)` over `v` = `[1 2 3]` and
`N` = `[4 5 6]` gives `[10 14 18]`, as `(+ (+ v N) (+ v N))` does, with `c`
counting 3; under `where: (> v 1)` it gives `[0N 14 18]`, still counting 3.
Each row read the whole `N` and the `update` answered a list of vectors, or a
`type` error under `where:`. A helper in the test now gives each row's
verdict, so an arm runs only for the rows that take it.

In an `update` with `by:`, a typed vector as long as the **source table**
follows the rows into each group. This applies to a bare output and to
elementwise operands, including a test or arm of a row-wise `if`. A dotted
global such as `my.Y` and a literal vector work the same way as `Y`
([#3627](https://github.com/RayforceDB/rayforce/issues/3627)).

```lisp
(set F (table [v g] (list [1 2 3 4] [0 0 0 1])))
(set Y [50 60 70 80])
(at (update {r: Y from: F by: g}) 'r)                            ; [50 60 70 80]
(at (update {r: (+ v Y) from: F by: g}) 'r)                      ; [51 62 73 84]
(at (update {r: (if (> v 1) (+ v [4 5 6 7]) v) from: F by: g}) 'r) ; [1 7 9 11]
(at (update {r: (sum Y) from: F by: g}) 'r)                      ; [180 180 180 80]
```

The first three updates used to raise `length` when a group was shorter
than the vector. A lookup such as `(at Y 0)` still uses the whole vector,
and `(if (> v 1) (list v Y) v)` keeps all of `Y` in each pair.
Other lengths keep their group rules. For example, `r: [4 5 6]` above raises `length` in the
one-row group. An argument a helper drops or reads only in an arm
it may skip need not raise a mismatch.

In an effectful update without `by:`, a test that reads only a global
vector can still read it whole. With `f` bound to
`(fn [x y] (let z y) x)`, `(> (f (* N 2) (+ v 1)) 6)` ignores the column,
as `(> (* N 2) 6)` does.

When planning leaves a helper as a call in an effectful update, it keeps
the argument whole if the helper reads it whole (`sum`, `count`, `reverse`,
`map`) or binds it in a nested `do`, as in
`(fn [x] (do (let y (+ x x)) y))`. The same applies if the helper reads
another global vector, has an effect, calls itself, or could be rebound
by the update. Without `by:`, naming a parameter `N` or reading `N` whole
elsewhere in the expression also keeps the argument whole. The per-row
pass looks through at most 8 nested helpers, 256 helper calls and 32 names
bound in one helper. A `let` written in the `update`
is read whole too. To keep the old answer, a vector
per row, bind the argument with a `let` in the `update` first:
`(let w (+ v N)) (h w)`
([#3080](https://github.com/RayforceDB/rayforce/issues/3080)).

```lisp
(set t (table [g h] (list [0 1 0 1 0 1] [0N 2 3 0N 5 6])))
(set H (fn [x] (let q 1) (first x)))
(at (select {v: (H h) from: t}) 'v)         ; [2]
(at (select {v: (H h) from: t by: g}) 'v)   ; [3 2]
(at (update {v: (H h) from: t}) 'v)         ; [2 2 2 2 2 2]
```

A helper whose `if` has a first condition that aggregates its argument,
`(> (sum i) 5)`, and that the planner leaves as written, because an arm of
the `if` has an effect or calls `raise`, or its frame binds a builtin's name
or calls a parameter (`(let + f)`, `(fn [i +] ...)`, `(f x)`), is called once in a
select without `by:`, as the direct call, over the whole columns or the
rows `where:` keeps: the condition is read over those rows, the arm it
takes runs once and an arm it does not take never runs, its `raise` included:
`(fn [x] (if (> (max x) 3) x (raise "low")))` over `[1 2 3 4]` is the column.
Until 2026-12 a helper with a `raise` beside an arm of the rows or a written
vector was called per row, its aggregate read over one cell
([#3157](https://github.com/RayforceDB/rayforce/issues/3157)). This rule does not cover a helper
directly inside an aggregate, such as `(sum (h x))`: the helper may still
run per row and take a different arm ([#2335](https://github.com/RayforceDB/rayforce/issues/2335)).
For an explicit call per row use `(map h x)`.

For the once-per-column call, the result is placed
as an `if` written in the query places it: one value is one row, spread
over the rows when an arm reads them; a vector of one is in every row
beside a row output; a column as long as the rows stands
beside them; a vector of another length is the output alone, and beside a
row output raises `length`. An effect-free outer `list` or `enlist` keeps its usual
per-row cells instead. When it wraps an effectful helper of this kind,
the helper still runs once. Wrapping its vector with `list` or `enlist`
gives a one-row list column, so a sibling column of four rows raises
`length` in either order. A later condition of the rows is read over the
column too, and an error is raised once, as the direct call raises it. A
helper written in place, such as one whose effect is a statement before
its `if`, `(fn [x] (set n 1) (if ...))`, answers as its body written in the
query: its statement runs once and an arm not taken with an effect does
not run, but an arm not taken with no effect that aggregates what reads no
column, `(sum (til n))`, is still reduced first, as in an `if` written in
the query. There, `sum`, `count`, `min`, `max`, `first` or `last` of
`(til n)` with `n` a written integer from 0 to 2^32 is read from its text,
with the same value and type, so the range is not made and the select's
memory does not grow with `n`, in the arm taken or not, beside the rows or
over no row, and an aggregate of a literal or global vector beside it reads
as it would without it. An aggregate with an effect in its argument,
`(count (do (set n 1) (til 4)))`, does not run in an arm not taken, and raises
nothing, `oom` included, when the conditions up to the arm taken each give one value, not one
per row: an aggregate, `(> (max x) 3)`, the call of a helper that gives one,
`(f x)`, or a global. A statement of a `do` or a `let` in the arm taken runs
before a condition or an aggregate written after it that reads what it sets;
one beside an `if` whose condition is per row,
`(do (set n (+ n 1)) (if (> x 2) x 0))`, may run once per row. Under a call the type stays the one the
arms give together: `(+ 1 (if (> (max x) 3) x (avg (do (set n 1) x))))` is F64, and so is
`(max (map outer x))` or `(max (o3 x))` where `outer`, or `o3` through `outer`,
calls a helper that halves its argument
([#3157](https://github.com/RayforceDB/rayforce/issues/3157)). That type is read
from a copy of the arm without its effects, each helper's body in place, which
never runs the arm. Names bind there as in the evaluator: a `let` or a
parameter to the end of its `do` or lambda, ahead of a column or a global of
its name, and a helper's body sees none of its caller's names; a builtin in
head position ahead of a column of its name. An `if` in the copy whose
condition reads a parameter or a `let` is read by what that holds, never by a
global or a column of the same name: with
`(set g (fn [q] (if (> (max q) 3) (do (set n 1) (* q 0.5)) q)))`,
`(+ 1 (if (> (max x) 3) x (max (g x))))` is F64 whatever the global `q` is, or
a column `q`, and `g` does not run. A condition is read over the whole
columns, its ranges and vectors as written. Where what a name holds is not
known, as an argument that calls a helper or has an effect, or one put in
for more than 512 forms in all, as when each of a chain of helpers passes
`(+ q q)` to the next, the type is that of the arm the condition guards. A
global table, dictionary or list the copy reads is typed by what it holds:
`(max (do (set n 1) (at t2 'p)))` over a float column `p` is F64. Where the
copy cannot be read safely, as with a closure or a local holding a
function, a function held in a list, dictionary or table, a list of more
than 64 items, a table of more than 256 columns, lists, dictionaries and
tables nested more than two deep, a nested `select`, a name a `set` in the
arm rebinds, a loop, a helper that calls itself, or a chain of more than 30
helpers each calling the next or about 4096 forms in all (helpers that each
call the next twice, 9 deep), the aggregate gives the type it gives of
numbers instead: I64 for `max`, F64 for `avg`; so does a copy that runs out
of memory over its one row, `(max (do (set n 1) (take x 100000000000000)))`:
the arm raises no `oom`. One that fits is built once, as the arm would build
it: `(take x 10000000)` there allocates its 80 MB, and a global or a
helper's result is read as the arm would read it. Over a per-row `if` in
the arm the type is that of the first arm.
When the arms have an effect, a condition in an arm not taken, in the value
of a `let` or the body of a lambda there too, is not read either, so the arm
taken is read over the whole column: with `rng` giving `(- (max v) (min v))`
and `u` setting a global,
`(if (> (max x) 3) (rng x) (do (let w (if (> (max x) 1) (u x) x)) (+ w 1)))`
over `[1 2 3 4]` is `3` on every row. Without an effect such a condition is
still read, and one that names a column has the arm taken read per row. An arm not taken with an effect but no
aggregate written in the query, `(if (h x) x (u x))` where `h` aggregates and
`u` sets a global, is not covered: `u` may still run per row.
With a condition per row, `(> x 2)`, or one that names an earlier output of one
value, the aggregate runs once, whichever arm is taken. A condition of a
global, `(if yes x (count (do (set n 1) x)))`, decides over no rows too: the
output is empty and the arm not taken does not run. An `if` with no effect
whose condition is a global, `(if (> n 0) x (count (raise "low")))`, still
reduces both arms, so its `raise` is the select's. `avg`, a range of a name or of a call,
`(sum (* 2 (til n)))`, an aggregate under a `do`, `(do (sum (til n)))`, an
earlier output named `til`, an output that is the aggregate alone,
`{r: (sum (til n))}`, and `by:` still make it
([#3143](https://github.com/RayforceDB/rayforce/issues/3143)), except
in the case that follows. In an output that is one value,
`(if (> (max x) 3) 7 (avg (til n)))`, an arm that the `if`'s tests before
it never take does not make such a range: `sum`, `avg`, `prod`, `count`,
`min`, `max`, `first` or `last` of `(til n)`, with `n` a written integer
or a global holding one, 0 or more, or of `+`, `-` or `*` of such a range
and a number, `(sum (* 2 (til K)))`, is left out of the reduction of the
other aggregates. The tests are then decided, once per output, from those
aggregates' values. An aggregate no test reaches is the same aggregate of
`0`, of the same type, so the answer is typed as before (`7.0` beside an
`avg`) and the select's memory does not grow with `n`. One a test reaches
is reduced once, over its range, as before; an arm that reads the same
range a test reduces, `(if (> (sum (til n)) 120) x (sum (til n)))`, reads
the test's value, the range made and reduced once. A helper whose one
statement is such an `if`, `(fn [x] (if (> (max x) 3) 7 (sum (til n))))`,
is written in place as that `if` when each of its first tests compares
written integers with `max`, `min`, `first` or `last` of an integer
column that holds no null, `count` of a column of numbers, or an
aggregate of such a range, `(< (sum (til n)) 0)`; every aggregate past
its first tests is of such a range, one a test reduces too when a test
is of a range; the columns its tests read are not the names of outputs,
as `x` is in `{x: (h x)}`; no arm writes a vector, as `[7]` does; no
other output calls a helper; and no output holds an aggregate of the
rows, such as a sibling `s: (max x)`, beside one that reads the rows, such
as an arm `x`. Its tests' aggregates and the `where:` then run once, a
sibling `s: (max x)` sharing the test's `max`, and the arm taken is made
once; a `where:` that keeps no row makes no range the test leaves out
either. Any other such helper has its tests asked first, by a select of
each test over the rows the `where:` keeps, which runs that aggregate and
the `where:` once more, and makes no range that test leaves out; a `[7]`
taken beside an `avg` so stays an `I64` `[7]`. A test those values cannot
decide, such as one that reads a global, counts its arms as reached, and
they are made. A test comparing two dates, two times or two
timestamps, such as `(if (> (max d) 2024.01.02) 7 (sum (til n)))` or
`(if (> (max ts) 2024.01.01D00:00:00.000000001) 7 (sum (til n)))`, is
decided too. Two written timestamps a nanosecond apart, which round to
the same `F64`, are decided as the select's own constant folding decides
them: where that folding compares their nanoseconds, the arm not taken
is not made; where it compares them as `F64`, the arms they guard are
made. Two integers, one past 2^53, written or an aggregate such as
`(max x)`, are decided the same way: where the folding compares two
integers exactly, `(> 9007199254740993 9007199254740992)` takes the first
arm and the other is not made; where it compares them as `F64`, equal,
the arms are made. Integers far enough apart to differ as `F64` too, or
equal, are decided on either. A date against a timestamp makes the arms
it guards. A test of other values, such as strings, `(== "a" "a")`, or
a null, `(> 5 0Nl)`, is decided from those values as before.
A quoted name, `(til (quote K))` or `(til 'K)`, is the
symbol, not the global `K`, and is run as written. The same holds in a
select whose outputs read the rows, such as an arm `x` beside the
aggregate, `(if (> (max x) 3) x (avg (til n)))`, written in place or in a
helper with a statement before its `if`. There the `if`'s first test,
which the output always runs, when made of written numbers and
aggregates of number columns and written numbers, such as `(max x)` or
`(max (+ x 1.5))`, has those aggregates reduced
with the select's other aggregates, once, over the rows its `where:`
keeps, reading only their columns; the test is decided from their
values, and the outputs keep the route they had, reading the rows as
before. An output that is such an aggregate alone, that no such test
reduces, a sibling `s: (sum x)` or `s: (avg f)` beside
`(if (> (max x) 3) x (sum (til n)))`, is reduced with them in the same
pass, once, and the range is not made either. A later test of a chain,
or a test of an `if` inside an arm, is not run ahead: it runs only if the output reaches it, as before. These
still make the range:

- a select with no other aggregate, such as `(if (> 1 2) 7 (avg (til n)))`;
- one over no rows, or, an `if` written in the query, one whose `where:`
  keeps none, when a test reads an aggregate of the rows;
- a test read row by row, `(> x 2)`, one of a column of times,
  `(> (max ts) T)`, or of a written time, `(> (max (+ x T)) T)`, one
  that reads another aggregate whose value is a time, one that reads a
  global, `(> K 2)`, calls a helper or has an effect;
- a test joined by `and` or `or`, such as
  `(if (and (> (max x) 3) (> (min x) 0)) x (avg (til n)))`;
- a test whose aggregate reads an output of the select, such as `x`
  after an earlier `x: (- x 10)`, or nests its columns more than 16
  calls deep;
- in an output that reads the rows, a test, at any place in it, with a
  value that is not a number that converts exactly to `F64`, other than a comparison of two dates,
  two times or two timestamps, each an aggregate or written: two written
  timestamps that round to the same `F64`,
  `(> 2024.01.01D00:00:00.000000001 2024.01.01D00:00:00.000000000)`,
  where the select's constant folding compares them as `F64`,
  a date against a timestamp, a null, an `F32`, or an integer past
  2^53 that this folding reads as `F64` to another answer, such as
  `(> (max x) 9007199254740992)` when `(max x)` is `9007199254740993`.
  The output then decides the test as it would without this route. Its
  aggregate, already reduced, is not reduced again when the select's
  constant folding decides the test with that value as exactly as the
  aggregate would. Otherwise it is reduced again, as for
  `9007199254740993` where it rounds to the bound as `F64`, or a null;
- an output that holds another aggregate of the rows besides the first
  test's, such as a sibling `s: (max x)` that reduces the test's own
  aggregate, one that is more than an aggregate, `s: (+ 1 (sum x))`, one
  of a column that an output names, `x: (sum x)`, a later test
  `(if (> (max x) 3) x (> (sum y) 0) x (avg (til n)))`, or an `if` in an
  arm;
- a parted table without a `where:`, or whose outputs may run a running
  function such as `sums`, and `by:`
  ([#3161](https://github.com/RayforceDB/rayforce/issues/3161)).

A helper whose whole body is an `if`, called by name or written in place
as a lambda, is reduced only in the arm its tests of aggregates take, as
its direct call runs only that arm, even when that arm is an `if` of the
rows: with `h` = `(fn [x] (if (> (max x) 0) (if (> x 1) (+ x x) x) (sum (til n))))`
over `v` = `[1 2 3 4 5]`, `(select {r: (h v) from: t})` is `[1 4 6 8 10]`,
`[6 8 10]` under `where: (> v 2)`, and the range is not made. Where the
tests take the arm, it is made once. A test with no aggregate, such as a
global or a written `true`, and the helper under a call, `(+ 1 (h v))`,
still make it
([#3629](https://github.com/RayforceDB/rayforce/issues/3629)).

**Migration for filtered parted tables ([#3297](https://github.com/RayforceDB/rayforce/issues/3297)).**
If `P` has rows but `where:` keeps none, a row arm such as `x` makes
`(select {r: (if (> (max x) 3) x (sum (til A))) from: P where: (> x 9)})`
return zero rows, just as on an in-memory table. With `A` set to `16`,
this used to return `[120]` on a parted table. If you need one value even
when the filter matches nothing, use scalar arms, for example `(max x)`
instead of `x`. An already empty source still gives `[120]` in this example.

An arm taken that is a written vector, `[7 8]`, or an
elementwise builtin's call of written values, including nested scalar
arithmetic such as `(+ [1 2] (+ 1 2))`, is that whole
vector. A literal or computed vector of length one gives one row on its
own, and spreads beside a row output in either order. An arm taken that raises, `(+ (sum s) 1)` over a symbol column,
raises in the select as in the direct call. Under `by:` each group's call
is the direct call on its rows, and a first condition that reads the rows
but no aggregate of them, `(> i 2)`, keeps the per-row call
([#2335](https://github.com/RayforceDB/rayforce/issues/2335)).

```lisp
(set T (table [i s] (list [3 1 4 1] ['p 'q 'p 'q])))
(set n 0)
(set ve (fn [i s] (if (> (sum i) 5) (+ [1 2] (do (set n (+ n 1)) 1)) 0)))
(at (select {r: (ve i s) from: T}) 'r)                  ; [2 3], n is 1
(at (select {r: (ve i s) from: T where: (> i 1)}) 'r)   ; [2 3], the call on [3 4]
(at (select {r: (ve i s) from: T where: (< i 2)}) 'r)   ; [0], no effect
```

A call of a helper whose body has statements before its value, named or a
lambda written in place, is written in place in a `select` or an `update`
before the query runs, as `(do <the statements> <the value>)` with the
call's arguments in place, and the query answers as that body written in
place. A helper whose one statement calls such a helper is written in place
with it, and a one-statement helper the value calls is written in place
inside it, as the planner writes one: with `hb` bound to `(fn [x] (concat x
9))`, `((fn [x] 1 (hb x)) v)` is `(concat v 9)`. Over three rows, `(h v)` with `h` bound to `(fn [x] 1 (concat x
9))` is `(concat v 9)`: `[1 2 3 9]`, and beside a row output the `length`
error; `((fn [x] 1 (at x 0)) v)` is `[1]`, as `(at v 0)`. So is the lambda
with no statement before its value, `((fn [x] (at x 0)) v)`, and one whose
value folds, `((fn [x] (fold + x)) v)`: one value, under `where:` and beside
an output such as `(count v)` too, as the helper by its name gives
([#2221](https://github.com/RayforceDB/rayforce/issues/2221)). A statement with
an effect runs once for the query, as in a `do` written in the query: in a
`select`, beside the rows, under `where:` and `by:`, and in an `update`. A
global the value reads is read after the statements, as written in place
([#2074](https://github.com/RayforceDB/rayforce/issues/2074)). A statement
may be a `let` of a name to a pure expression that names no parameter: the
`do` written in place binds it for the statements after it and the value,
and for nothing else, so a parameter or `let` of the caller, or a global, of
that name keeps its value. `(fn [x] (set n (+ n 1)) (let y 2) (+ x y))` is
written as `(do (set n (+ n 1)) (let y 2) (+ v y))`. A global the body reads
may hold a dict or a table: with `D` a dict whose `s` is `5`,
`(fn [x] (let q D) (if (> (count (at q 's)) 2) x 0))` given `v` over four
rows is `[0 0 0 0]` alone, beside an aggregate and beside a column, and
`[0 0 0]` under a `where:` keeping three, as the `do` written in place is.
Until 2026-12 such a helper was called once, and its one value was one
row: `[0]` alone, beside an aggregate and under `where:`, and a table's
column given in the arm taken stood whole in every row beside a column
([#2641](https://github.com/RayforceDB/rayforce/issues/2641)). In the
helper's body a literal symbol is the symbol, so `'s` there names no
output of the query; over a table with a column of that symbol's name the
helper is called, as the `do` written there would read the column. An argument
`(prior f v)`, with `f` a pure builtin, is written in place as any pure
argument is. A call in the `by:` key whose statements have an effect is
written too, so the effect runs once, and in an `update` the key then groups
as the `do` written in place does. Several calls are written when each one's
statements with an effect only `set` a name bound to no function to a pure
value: two calls of `(fn [x] (set n (+ n 1)) (+ x 1))` run the `set` once
each. A helper written inside the value of one with an effect counts as
another call, so `(fn [x] (set n (+ n 1)) (hb x))` is written with `hb`
inside it: `[1 2 3 9]`, the `set` run once. A statement with an effect may
read a column, which it reads whole, or the rows `where:` keeps, as the
`do` written in place does:
`(fn [x] (set n (+ n (first v))) (+ x 1))` adds the column's first value to
`n` once, where called row by row it added each row's
([#2092](https://github.com/RayforceDB/rayforce/issues/2092)). In a
`select`, an argument that is a running call, such as `(msum 2 v)`, `(sums
v)` or `prior` of a lambda, is first evaluated over the whole table into a
column (see [Running functions under
`where:`](#running-functions-under-where)), and the call is then written as
it is when handed a column. `(fn [x] (let y 2) (if (> (count x) 2) x y))`
handed `(msum 2 v)` gives the `msum` itself, as the direct call does, and a
statement with an effect runs once. Before, the helper was called once per
row, took the `else` arm in every row and ran its effect once per row
([#2153](https://github.com/RayforceDB/rayforce/issues/2153)).

```lisp
(set t (table [v] (list [1 2 3])))
(set h (fn [x] 1 (concat x 9)))
(at (select {r: (h v) from: t}) 'r)                  ; [1 2 3 9], as (concat v 9)
(at (select {r: (h v) from: t where: (> v 1)}) 'r)   ; [2 3 9]
(select {a: v r: (h v) from: t})                     ; length error
(set n 0)
(set e (fn [x] (set n (+ n 1)) (+ x 1)))
(at (select {r: (e v) from: t}) 'r)                  ; [2 3 4]; n is 1
```

A helper a parameter or a `let` holds, called in the query's own clauses,
is written so too, as its own name is: with `L` bound to `h` above,
`(L v)` is `[1 2 3 9]` and a statement with an effect runs once, where `L`
was called once per row
([#2753](https://github.com/RayforceDB/rayforce/issues/2753)). The `do` it is
written in, and a `let` among its statements, are the builtins: a local or
a global of those names does not change them. In a function, a query sees
only the function's locals its own text names, so a parameter or a `let`
named like a builtin the helper's body calls, `concat` in
`(fn [concat L] (select {r: (L v) from: t}))`, does not change the helper
either: it answers as its own name, where it was called once per row
([#2757](https://github.com/RayforceDB/rayforce/issues/2757)); in
`(do (let concat ...) ...)` at the top level, whose locals every name in
the query sees, the call is kept, by its own name too. The other locals
are still there for what reaches a name given at run time: `eval`,
`resolve`, `alter`, `insert`, `update`, `delete` or `upsert` of a computed
target, a call through a computed symbol, or a lambda made in the form
whose body uses one of them sees every local, by any name it is reached
through, as before. A helper
whose body is one expression so held answers as its own name too (below).
The call is left as written, and a
`select` calls the helper once per row while an `update` calls it once,
when a statement binds a lambda or names a parameter (`(alter 'x set 0 7)`,
`(let y x)`), when a `let` binds a parameter's name or a column's (written
in place, an aggregate of the name would read the column,
[#2108](https://github.com/RayforceDB/rayforce/issues/2108)), binds a name
to an expression with an effect, a `let` or a lambda, or binds a name the
call's arguments or a helper written inside the value also name, when an
argument is a scan, a fold or a map, when the value
holds a lambda,
when a statement with an effect or the body reads a column, or the value
after such a statement a global, that an earlier output of the `select`
names (written in place, the name would read
that output; the names the call's arguments bring do not count, whatever
the earlier outputs are called), when a name the call would copy into the
query (a global the statements or the value read or set, a helper or
builtin the body calls, a column the body reads) is a parameter or a `let`
of the calling function or `do` that the query can see, which written in
place would read or set that local instead (a compiled function's query
sees the locals its text names), when the expression has an effect outside the helper's statements,
for a closure, and in `where:`. In the `by:` key a pure helper keeps its
route, and so does a call in a `select`'s bare key whose written text would
name the key otherwise: a computed key is named by the last bare name among
its arguments, so `(h v)` is named `v` where the `do` would be `key`, and
it runs once per row. Every call of a query is left as written when another
clause or output has an effect, which could rebind the helper before the
call runs (`(select {a: (set f g) r: (f v) from: t})` calls the new `f`),
and when more than one call is written, a helper written inside a value
among them, and one of them keeps a statement with an effect other than a
`set` of data, or a `set` of a name bound to a function: `(fn [x] (alter
'n concat 1) (hb x))` gives a list in each row and runs the `alter` once per
row
([#2092](https://github.com/RayforceDB/rayforce/issues/2092)). Several
calls beside one that keeps an effect are left as written, too, when one of
them reads a global, in its body or in a helper it calls, which written in
place would be read when the query starts, before the `set` changed it. A
call whose body calls a helper with an effect is left as written, alone or
beside others: written inside, that helper would run once where the call
runs it per row. Until the
query answers their written forms right, these calls are left as written
too, with the answer and count they had: a call with a `let` or a `prior`
argument, a call in the `by:` key, and calls beside another that keeps an
effect, whose written form holds a `reverse`, `asc` or `desc` of a value not
known to be a vector (only a column, a vector literal, a `let` of one, a
`prior` over one and an atomic builtin such as `+` over one are known;
written in place, the body can answer apart from the direct call, as
`(asc (sum x))` handed `5` reads `(sum 5)` over the rows) or a `prior`
under `if`, `and`, `or` or another form that evaluates its operands as it
goes, or, in an `update`, anywhere beside an `if` (under another such form
the written form raises `type` in a `select` and `nyi` or `type` in an
`update`; under `if`, `and` and `or` it reads the whole column and answers
as the call left as written, which costs less,
[#2118](https://github.com/RayforceDB/rayforce/issues/2118)), and a call
handed a `prior` whose body reads a global's value, which a `select`
answers as the direct call, the global's value an atom, a vector or a
string
([#2119](https://github.com/RayforceDB/rayforce/issues/2119)); in an
`update` such a call whose value is one value is spread over the rows
before a call around it reads it, `(sum (h (prior - x)))` adding a copy
per row
([#2243](https://github.com/RayforceDB/rayforce/issues/2243)). When a call
with a `let` or a `prior` argument, a call in the `by:` key, or several
calls one of which keeps an effect, are left as written, the query's other
calls are written only as they were before
[#2092](https://github.com/RayforceDB/rayforce/issues/2092), so every call
keeps the answer and count it had.

When a helper the planner does not inline keeps its per-row call in a
`select`'s row output (not in an aggregate), whether it is named or written
in place, an effect in one of its arguments runs once per row as well, so
another argument that reads a global can see what an earlier row wrote to
it. A helper called with the whole column instead, one whose body applies a
whole-column verb to its argument as in
[Whole-column projections](#whole-column-projections), runs the effect once.
With `f` bound to `(fn [a b] (+ a b))`, `T` holding `x` of `[1 2 3 4]` and
`n` set to `0`, `(select {v: (f x (do (set n (+ n 1)) n)) from: T})` gives
`v` of `[2 4 6 8]` and leaves `n` at `4`, where the same `update` and the
direct call `(f (at T 'x) (do (set n (+ n 1)) n))` run the effect once over
the whole column: they give `[2 3 4 5]` and leave `n` at `1`. To run the
effect once, do it before the `select`:
`(do (set n (+ n 1)) (select {v: (f x n) from: T}))` gives `[2 3 4 5]` and
leaves `n` at `1`
([#3658](https://github.com/RayforceDB/rayforce/issues/3658)).

A call whose head is computed rather than written as a name, such as a
dictionary lookup `((at D 'f) i c)`, a helper's result `((rf) i)` or `first`
of a list `((first (list reverse)) i)`, means the call of the function the head
gives. In a select without `by:`, a head that reads no column and has no
effect is evaluated once. A builtin it gives is called as if written by its
name, when that name holds it there. A lambda it gives with nothing captured
(no closure) is called as its text written in place. So
`(sum ((at D 'f) i c))` with `D` holding `filter` gives what
`(sum (filter i c))` gives, and `(first ((at D 'r) i))` under a `where:`
gives the first of the kept rows reversed, not one cell. This rule applies even
with 64 or more other outputs before or after the call
([#3477](https://github.com/RayforceDB/rayforce/issues/3477)).
A head that gives a closure, `((mk 0) i)`, is a [call of that closure](#closures). Any other computed
head is called row by row: one that reads a column, or a name the select
itself binds (an earlier output, a `let`), has an effect or fails, and every computed head of a select that can have an effect in any
clause (a helper that sets a global, a lambda the head gives that does) ([#1815](https://github.com/RayforceDB/rayforce/issues/1815)).

Under `by:` the same holds for a head that gives a builtin, outside an
aggregate's arguments: `((at D 'r) i)` is each group's rows reversed, as
`(reverse i)` is. A computed head left as written there (one giving a lambda,
or one the rules above keep) is evaluated per group, so it reads each group's
rows too. Inside an aggregate's arguments the head is left as written: the
aggregate already reads each group's rows of its operand
([#1772](https://github.com/RayforceDB/rayforce/issues/1772)).

A lambda written in place that reads a column under `by:`, through an
argument or its body, reads each group's rows, as the same lambda bound
to a name does: over `g` of `['a 'b 'a]` and `v` of `[1 2 3]`,
`((fn [x] (concat x 9)) v)` and `((fn [] (concat v 9)))` are
`[[1 3 9] [2 9]]`, as `(concat v 9)` is, not the whole column in every
group. An effect in its body runs as often as the named lambda's, once
over the table and once per group. A call whose argument has an effect
is left as it was, and runs its effects once
([#2078](https://github.com/RayforceDB/rayforce/issues/2078)). So does one whose
value folds or indexes its argument, and in an `update` with `where:` it
reads the kept rows: by `y` over `i` `[3 1 4 1]`, `((fn [x] (- x (fold + x)))
i)` is each group's `i` less that group's sum, as the helper by its name gives
([#2478](https://github.com/RayforceDB/rayforce/issues/2478),
[#2449](https://github.com/RayforceDB/rayforce/issues/2449)).

A helper with no effect, written in place, whose body is one `if` with
an aggregate condition, `(> (sum i) 8)`, and an arm that is a vector by
its text, `(+ [1 2] 1)`, is called once too, as the direct call, over the
whole columns or the rows `where:` keeps: an arm the direct call takes and
that raises, a `sum` of a symbol column, raises in the select, rather than
each row's cell reading the condition alone and taking another arm. Under
`by:` each group makes its own choice, and a first condition of the cell,
`(> i 2)`, still chooses an arm for each row
([#2335](https://github.com/RayforceDB/rayforce/issues/2335)).

```lisp
(set T (table [i s] (list [3 1 4 1] ['p 'q 'p 'q])))
(set va8 (fn [i s] (if (> (sum i) 8) (+ (sum s) 1) (> (sum i) 5) (+ [1 2] 1) 0)))
(select {r: (va8 i s) from: T})                       ; type, as (va8 [3 1 4 1] ['p 'q 'p 'q])
(at (select {r: (va8 i s) from: T where: (> i 1)}) 'r) ; [2 3], the call on [3 4]
```

A helper with no parameters, `(fn [] (count i))`, is written in place as one
with parameters is: written in place, `((fn [] (count i)))` over four rows is
`[4]`, as `(count i)` is, under `where:` the count of the kept rows, and
beside a row output that value spread over the rows; in an `update` it is
the same as a condition of an `if`, so `(if ((fn [] (== (first y) 'q))) (til 4) i)`
takes one arm for every row. A named helper with no parameters is written
in place too: with one statement, `(s)` with `s` = `(fn [] (sum i))` is `[9]`,
as `(sum i)` is, and under `by:` in an aggregate it answers as `(sum i)` there;
with statements before its value, it is written as `(do ...)`, as above, and a
statement that reads a column runs once over the column. An `if` whose
condition is a lambda call, in place or named, with or without parameters,
takes one arm for every row as the condition written in place does:
`(if (g) (til 4) i)` with `g` = `(fn [] (== (first y) 'q))` is `i` when the
first `y` is not `q`.

<a id="aggregate-helper-conditions"></a>
In a `select` or `update` without `by:`, an output of the form
`(if (f x) a b)` or `(if (f x) a)` can call a helper that binds a local
or has a side effect. When the helper returns a single comparison of an
aggregate, it runs once when reached, before the chosen arm. The helper
can be named or written in place and can take no arguments. This rule
covers a direct call in a single test. It does not cover chained tests,
an `if` inside another expression, or compound predicates such as `and`.
A row test inside the chosen arm still runs in row order, including
inside arithmetic or a chain of tests. The other arm runs no effect
and raises no error of its own. If it has no effect, it still counts
towards the type of the column.

The helper can read a parameter or local of the function that runs the
query, passed as an argument or read by a lambda written in place. Such a
local hides a column or global of the same name. When it holds one value,
as `k` does in `(fn [k] (select {r: (if (f x k) x 0) from: t}))`, it is
that value. When it holds a vector, this rule does not apply and the
query keeps its previous evaluation path.

The planner checks this rule without running the helper, and it has two
limits. The first is a shared visit count: it follows at most 1,024 helper
calls for one condition, counting every branch it walks. A helper whose
arms call different nested helpers therefore stops being recognised after
about 8 levels, because the calls double at each level. The second is a
nesting depth: a chain of helpers each calling the next is followed for
about 60 levels. Past either limit, the query keeps its previous
evaluation path, which can test each cell. Write the aggregate comparison
directly to avoid both limits.

For example, with `f` defined as `(fn [v] (let m (max v)) (> m 3))` and
`x` equal to `[1 4]`, `(if (f x) x 0)` returns `[1 4]` and `m` stays local.
Under a keyless `where:`, an arm that reads no row, such as `[7 8 9 6]`, is
taken whole, as for the `if` written in the query
([An `if` whose arms read no row](#an-if-whose-arms-read-no-row)).
The choice alone does not determine the height of a select. As a lone
output, `(if (f x) 1 0)` still gives one value per row, `[1 1]`, while
`(if (> (max x) 3) 1 0)` gives `[1]`. To test each row and keep per-row
effects, compare the cell itself, as in `(fn [v] (> v 3))`. That test
still runs per row if an earlier statement computes an unused aggregate.

A helper whose one statement is an `if` on conditions of
aggregates answers as that `if` written in the query, alone or inside
elementwise builtins: with `g` = `(fn [] (if (> (sum i) 5) (sum i) (sum s)))`
over a symbol column `s`, `(g)` is `[9]`, `[7]` under `where: (> i 1)`,
`(+ 1 (g))` is `[10]`, and beside a row output the value stands on every row
([#2179](https://github.com/RayforceDB/rayforce/issues/2179)). Such a helper
with no parameters answers as that `if` written in the query also when it
has an effect or a `raise`, the effect running once and only in the arm
taken, and when the `if` written in the query raises, the select then raising
that error, as the direct call does: `(fn [] (if (> (sum i) 5) (sum s) i))`
raises `type`, `(fn [] (if (> (sum i) 5) (do (set n (+ n 1)) i) 0))` is `i`
with `n` counted once
([#2223](https://github.com/RayforceDB/rayforce/issues/2223)). So it raises
beside another such helper that answers, as both written in the query do:
`{a: (g) r: (h)}` with `h` the helper raising `type` raises `type`, where
it gave `g`'s value and `h`'s rows
([#2481](https://github.com/RayforceDB/rayforce/issues/2481)). A helper
with parameters, each handed a column or an atom, answers so too when its
`if` has a condition of aggregates that reads no row column and arms that
read no row column and are no literal vector: `((fn [i s] (if (> (sum i) 8)
(+ (sum s) 1) 7)) i s)` raises `type`, as its direct call does, where it gave
`[7 7 7 7]`; `(fn [i] (if (> (sum i) 5) (raise "mid") 0))` raises `mid`; and
`(fn [i] (if (> (sum i) 5) (do (set n (+ n 1)) 7) 0))` is `[7]` with `n`
counted once, where it gave `[0 0 0 0]`. Over no rows, as with a `where:`
that keeps none, such a helper keeps its route and answers as it did:
`(fn [o] (if (> (sum i) 5) (sum i) (sum s)))` called as `(g1 i)` gives
no rows, where the same `if` with no parameter raises `type`. A helper handed
a call, or whose arm reads the rows, keeps its route, and is still called
cell by cell
([#2342](https://github.com/RayforceDB/rayforce/issues/2342)). So does one
whose later condition reads the rows, `(> i 2)`, or whose arm is a vector by
its text, `(+ [1 2] 1)` or `(addv [1 2] 1)`: it is called once over the
whole (kept) columns, as its direct call is, and its taken arm runs
once ([#2335](https://github.com/RayforceDB/rayforce/issues/2335)). One whose
`if` calls `raise` is still written as its `if`, a computed vector arm too:
`(fn [i s] (if (> (sum i) 50) (raise "mid") (+ [1 2] 1)))` is `[2 3]` once,
and under `where:` such a vector arm beside an output `[2 3]`, `(+ [1 2] 1)`
or an `if` written in the query is the helper's value over the kept rows,
each output as over those rows selected first, not a copy per row. A helper
written in place reads the names its caller binds, as its direct call does,
so a builtin it calls through a `let` or a parameter of that caller is that
builtin there too: with `G` a `let` of `.sys.exec`, the taken arm
`(G "true")` runs once and gives `0` on every row, and on a restricted (`-U`)
connection it raises `access`
([#2496](https://github.com/RayforceDB/rayforce/issues/2496)). Otherwise the
helper keeps its old route, mostly row by row, when an arm holds an `if` or
reads a column other than elementwise (`(reverse i)`, `(sums i)`), when the
output holds an aggregate of its own (`(+ (max i) (h i))`), when the body
names an earlier output, or, with neither an effect nor a `raise`, over an
empty table when an arm reads a column. An `if` with a
fallback whose condition and arms are each one value, `(at i 2)` or a
constant, is one value, written in the query or in a helper: over five rows
`(if (> (count (at v 2)) 2) (at v 2) 0)` is `[0]`, where it gave `0` on
every row
([#2250](https://github.com/RayforceDB/rayforce/issues/2250)). A lambda with no parameters whose body applies a verb to
an aggregate, or is a running call, answers as its body written in place:
`(til (count i))` is `[0 1 2 3]`, `(sum (reverse v))` one value, and
`(prior - i)` or `(msum 2 i)` read the whole (kept) column, or each group's
rows under `by:`. A whole `enlist` of aggregates as a select's only output
is one value, `[4]` for `(enlist (count i))`, the value the call gives
outside a query, whether written alone, through a name bound to `enlist`,
in a helper with or without parameters, or in a lambda written in place;
under `where:` it is the kept rows' `[2]`, over no kept row `[0]`. Beside
another output of one value, such as `q: (count i)`, it is one value too and
the select one row, as written alone. Beside a
row output, under `by:` and in `update` it is that value on every row,
`[4 4 4 4]` ([#2166](https://github.com/RayforceDB/rayforce/issues/2166);
before, every spelling but the one written alone gave one value per row). A
helper given a column whose value is a whole `enlist` of one collection,
a named one over a global table's column, `he` = `(fn [x] (enlist (at T2 'b)))`,
or one, named or written in place, over an aggregate such as
`(enlist (top x 2))`, is one value the same way in a keyless select: beside
a row output the collection is in every row, in either order, where it
raised `length` (under `by:` each group holds it as one cell, and `update`
still raises `length`). Such a helper that reads no row, one with no
parameters, `(fn [] (enlist (at T2 'b)))`, or one given a constant,
`(he 1)`, still raises `length` beside a row output, and so does an enlist
of a whole-column verb of the rows, such as `(enlist (distinct x))`. A
constant's `enlist`, `(enlist 5)`, is a constant: every row holds it, also
through a name bound to `enlist`, which had given `[5]` alone and the
`length` error beside a row output. A named helper
with no parameters whose body calls `in` or `not-in`, such as `(g)` with
`g` = `(fn [] (in 'q y))`, answers as its twin, `(in 'q y)`, one value over
the kept rows ([#2062](https://github.com/RayforceDB/rayforce/issues/2062)).
A lambda given an atom as its parameter list, `(fn 0 ...)`, is left as
written ([#2126](https://github.com/RayforceDB/rayforce/issues/2126),
[#2142](https://github.com/RayforceDB/rayforce/issues/2142)).

```lisp
(set T (table [i c] (list [10 20 30] [true false true])))
(set D (dict ['f 'r] (list filter reverse)))
(at (select {s: (sum ((at D 'f) i c)) from: T}) 's)               ; [40]
(at (select {r: (first ((at D 'r) i)) from: T where: (> i 10)}) 'r)  ; [30]
```

Element-wise builtins work row by row on every route. The text renderers
`format`, `repr` and `.json.format` are element-wise: over a column each gives
one string per row in a projection, in `update`, in a `by:` output (each
group's rows) or key, in an aggregate's argument and in `where:`
([#1594](https://github.com/RayforceDB/rayforce/issues/1594)).

Because a whole-column verb changes the row count, it cannot be mixed with a
full-length column in the same query — pairing `(distinct price)` with a plain
`sym` column raises a `length` error. Project the single reshaped column on its
own, then compose further clauses (`asc:`, `take:`) or an outer `xasc`/`xdesc`
around it.

### Closures

A closure is a lambda that holds a value of the function that made it, as `hs`
below holds `n`. An output that calls one is evaluated as it is written, once,
over the rows the direct call would be given: every row, the rows `where:`
keeps, or each group's rows under `by:`. This holds for both `select` and
`update` ([#2202](https://github.com/RayforceDB/rayforce/issues/2202)).

With a nonempty boolean vector as the condition, an `if` in the output skips
an arm that no row takes. Under `by:` only the group's rows count. Each arm
that runs still sees **all** those rows, so the sum below is 9 even though
only two rows take it. A skipped arm whose number type is known without
running it still promotes the result as the direct call would: beside a
skipped `0` an I16 arm gives I64, and beside a skipped `2.5` an integer or F32
arm gives F64. Known means a literal, a column, a local or global, or an `if`
of these whose conditions are known the same way, read as the direct call
tests them (a true scalar picks its arm, a false one the rest). A skipped arm
computed by a call, such as `(* i 2.5)`, adds nothing, and nor does one that
is no number: beside a skipped `'a` the result is the taken arm's, where
evaluating both arms raises `type`. Use `(as 'F64 ...)` on the result to
require a type. To run an effect unconditionally, move it before the `if`.
Over no rows, with an empty condition, or inside the closure's body, a vector
`if` still evaluates both arms
([#3573](https://github.com/RayforceDB/rayforce/issues/3573)).

```lisp
(set T (table [i k] (list [3 1 4 1] [1 1 2 2])))
(set hs ((fn [n] (fn [x] (+ n (sum x)))) 0))
(at (select {r: (hs i) from: T}) 'r)                    ; [9]
(at (select {r: (hs i) from: T where: (> i 1)}) 'r)     ; [7]
(at (select {r: (hs i) from: T by: k}) 'r)              ; [4 5]
(at (select {r: (- i (hs i)) from: T}) 'r)              ; [-6 -8 -5 -8]
(at (select {r: (if (> i 1) (hs i) 0) from: T}) 'r)     ; [9 0 9 0]
(at (select {r: (if (> i 0) (hs i) (raise "boom")) from: T}) 'r) ; [9 9 9 9]
```

- **It is called once**, at its output's turn: an effect in it runs once for the
  query, once per group under `by:`, and not at all when there is no group.
- **It is known by the function the call reaches**, not by a name: a closure bound
  to a name, held by a list or a dict, made by a helper, `((mk 0) i)`, made and
  called inside one, `(fn [x] ((mk 0) x))`, handed over by an expression,
  `(ap (if true hs f) i)`, called by a helper, a lambda in place, `map`, `apply`
  or a fold, in an `if`'s arm, under another call, or by `eval` of a quoted
  call. A lambda a helper makes is a closure when it mentions a parameter or a
  `let` of the helper. An output that calls a closure in one arm of an `if` is
  evaluated so whichever arm runs.
- **These calls are not found**, and the output is evaluated as one that calls no
  closure, row by row without `by:`: a function picked by a value known only
  inside the call, `(at fs (count i))` or a helper's `(at fs n)`; one read out
  by `get` or `resolve`, or by `eval` of text `parse` made; the functions in a
  list that `map` or a fold passes to its function one by one; a `try`'s
  handler; a closure that a fold gives, `((fold (fn [a b] (mk b)) 0 [1 2]) i)`,
  or a `try`, `((try (mk 0) 0) i)`, or one read out of a dict made in the query,
  `((at (dict [a] (list (mk 0))) 'a) i)`; a lambda that a helper wraps around
  its argument and hands to itself by `self`; a ninth or later argument of a
  helper. The search stops at 128
  helpers (each counted once for the functions it is handed), 256 names in
  scope and 65,536 forms. Past any of these the call is not found either, with
  no message: a closure called under 256 names in scope is called once, under
  257 once per row.
- **Under `by:`, an output that reads a closure's output reads its value**, each
  group's own: in `{m: (hs i) n: (+ m 1)}` the closure runs once per group.
- **An aggregate around the call** reads the closure's value: `(sum (hs i))` is 9.
- **Without `by:`, its value has its place by its length.** One value, or a
  collection of one element, is one row, or is spread beside a row output. A
  collection as long as the rows is a row output. One of another length is the
  output when no row output stands beside it and no later output reads it;
  otherwise it is a `length` error.
- **One value keeps the rows, as a literal does**, when the output names no
  column, `(hs 5)`, or names one outside the closure's call and any aggregate,
  as the membership `(in (hs i) i)` does. Beside an aggregate it is one row.
- **An earlier output that is one value** is read as that value.
  `{m: (max i) r: (hs (+ m i))}` adds 4 to each row's `i`, then sums.
- **A running function in a closure**, or in an argument of its call, runs over
  the kept rows or the group's rows, not the whole table as it does elsewhere
  in a query ([Running functions under `where:`](#running-functions-under-where)).
- **A vector as long as the table** that the closure itself reads is the whole
  vector, so adding it to fewer rows is a `length` error. Read beside the call,
  `(* W (hs i))`, it lines up with the rows, over a parted table too; an update
  with `by:` raises `length` for it, as for any expression. Where the same
  output reads it whole, `(at W 3)`, it is the whole vector.
- **A closure that calls itself** on a smaller argument is handed the column, so
  a test meant for one value does not end it. Call it per element with `map`.

Two things keep their own rule. A lambda written in the query's own text is a
lambda in place, not a closure.
And a `do` of several forms around the call keeps the rule of a `do`
([`do` inside a query](../language/control-flow.md#do-inside-a-query)).

### Joining text with `concat`

In a query `concat` joins strings row by row: over a STR column `c`,
`(concat c "!")` gives each row's text with `!` after it, and two string
columns join cell by cell. Three or more operands join row by row too,
symbols included: `(concat y "-" z)` over symbol columns gives a symbol per
row.

`concat` and `type` called on literals answer as the direct call outside a
query, whichever name calls them: the builtin's own name, a global bound to
it, or a `let` or a parameter holding it. Two string literals are one text
value, so over four rows `(first (concat "ab" "cd"))` is `"a"` and, under a
`where:` keeping two rows, `(count (concat "ab" "cd"))` is `4`; a `concat`
of literal vectors and atoms is the vector it makes, whole, at any length
(see [Aggregate sources](#aggregate-sources)); and `(sum (type [7 7 3]))`
beside a column is `I64` on each row, as `(sum 'I64)` is. Until 2026-12 the
own name read the two strings row by row (`"abcd"` and the row count), and
refused the `sum` of `type` ([#2679](https://github.com/RayforceDB/rayforce/issues/2679)).
The same holds for operands that read no row without being written: a name
holding a vector, a string or an atom, and a pure builtin's call on such
operands, `(concat V 1)`, `(concat (upper s0) "cd")` or `(type (til 3))`, in
a select and an `update` alike. With `S` bound to `"ab"`, `(concat S "cd")`
is the text `"abcd"`, where the own name gave the symbol `abcd` a row, and
`(count (concat S "cd"))` is `4`
([#2689](https://github.com/RayforceDB/rayforce/issues/2689)). Under `by:` an aggregate of such a text `concat` reads the
one text value in each group, by every spelling, a global alias included:
`(first (concat "ab" "cd"))` by a key of two groups is `["a" "a"]` and its
`count` `[4 4]`, where each group read the text a row, `"abcd"` and the
group's row count, and its `sum` is `["abcd" "abcd"]`, where it was a
`type` error ([#2694](https://github.com/RayforceDB/rayforce/issues/2694)). A string written or held by a name reads
the same way: `(count "abcd")` is `4` in each group (see
[An aggregate of a string atom](#an-aggregate-of-a-string-atom)).

A `concat` of two operands with a symbol operand, a column or an atom,
answers as the direct call on the same values ([#2051](https://github.com/RayforceDB/rayforce/issues/2051)). A string beside symbols
is a `type` error; a symbol or a symbol column is appended, and the longer
vector is treated as any other vector of its length: it is the output of a
select alone, a `length` error beside the rows or in `update`, and under
`by:` each group gets the direct call over its own rows. An operand is
judged by the value it gives, however it is written: an `if` whose arms give
the symbol column, or a `do` or a `let` giving it, is that column, and a cast
`(as 'SYM s)` gives symbols, in select and update alike. A helper, or a
lambda written in place, whose body is such a `concat` answers as the
`concat` written in its place, under `by:` too, whether its arguments are
columns or computed (a cast among them).

In a select without `by:`, a helper's body may call `concat`, `enlist`,
`til`, `distinct` and the other collection builtins the planner does not
lower row by row through any name that holds them: the builtin is judged by
the function, not the name. With `cc` bound to
`concat`, `(fn [x] (cc x 9))` answers as `(fn [x] (concat x 9))` does, as
`(concat v 9)`, where it ran row by row, a list per row; with `en` bound to
`enlist`, `(fn [x] (en 5))` is `[5 5 5 5]` over four rows, as with `enlist`
([#2201](https://github.com/RayforceDB/rayforce/issues/2201)). Under `by:`, in an `update`, and for a
builtin the planner lowers row by row (`sums`, `top`, `at`), a helper calling
an alias runs as written ([#2250](https://github.com/RayforceDB/rayforce/issues/2250)), and so
does one whose alias is also the name of a column or of an earlier output. A name a frame around the select binds to another function is not
the helper's: the body still calls the global builtin.

A lambda written in the query reads the names of the frame the query runs
in, as its direct call does. A `let` or a parameter there holding a builtin
with no effect that calls no function it is given (`neg`, `count`,
`reverse`, `+`) is that builtin in such a lambda, as a global bound to it
is: with `G` bound by a `let` to `neg`, `(fn [] (G (sum i)))` over the
column `[3 1 4 1]` is `[-9]`, one value, as with `neg` itself and as the
direct call's `-9`, where it was one value per row
([#2503](https://github.com/RayforceDB/rayforce/issues/2503)). So is a
`let` or a parameter there holding a helper that captures nothing, with or
without statements before its value: it is that helper, as a global bound
to it is, so `(fn [x] (- x (g x)))` with `g` bound to `(fn [z] 0 (sum z))`
over `[1 2 3]` is `[-5 -4 -3]`, and a statement with an effect runs once,
where the lambda was called once per row
([#2755](https://github.com/RayforceDB/rayforce/issues/2755)). Such a
lambda whose calls are of pure builtins, as an alias of one is, is written
into the query in its place the same way: with `G` bound to `distinct`,
`(fn [] (if (> (sum i) 5) (G [7 7]) i))` takes the arm the whole column
takes, as with `distinct` itself, where it read the `if` row by row and
gave the column
([#2510](https://github.com/RayforceDB/rayforce/issues/2510)). So it is
in such a lambda for a global alias of a builtin the planner lowers row by
row (`reverse`, `asc`, `desc`, `at`): with `GR` bound to `reverse`,
`(fn [] (if (> (sum i) 5) (GR [7 7 3]) i))` takes the arm the whole column
takes, as with `reverse` itself, where it read the `if` row by row and gave
the column, and `(fn [] (GR [7 7 3]))` is `[3 7 7]`, the direct call's
value, where it was one per row. A `let` or a parameter holding such a
builtin is that builtin there too, except one holding `at`, whose call
stays as written while its bare call is read row by row
([#2529](https://github.com/RayforceDB/rayforce/issues/2529),
[#2535](https://github.com/RayforceDB/rayforce/issues/2535)).

Such a `let` or parameter called in the query's own clauses, outside a
lambda, is written there with the builtin's own name and answers as it,
unless the query binds either name again, a column has either name, the
own name holds another function where the query runs, or the query has an
effect in a clause or a helper it calls, which could bind the own name
again; such a query reads the local's call as before. With `G` bound by a
`let` to `neg`, `(G [7 7 3])` is `[-7 -7 -3]` once, as `(neg [7 7 3])` is,
where it was that value in every row, and over a table with no rows it is
the same value, not an empty column; with `G` bound to `at`,
`(G i [1 3])` is `[1 1]`, where it read each row's cell and raised `type`
([#2529](https://github.com/RayforceDB/rayforce/issues/2529)). So is a
`let` written inside an output's `do`, under the same conditions: beside
an aggregate, `(do (let L +) (L 1 2))` is one row, `[3]`, as `(+ 1 2)`
is, and counted under `where:` it is `1`, where it was one value per row
and the count of the kept rows; `in` and `not-in` so bound answer the
same way, `(do (let L in) (L 1 [1 2]))` beside `(sum x)` is `[true]`
([#2737](https://github.com/RayforceDB/rayforce/issues/2737)).

A `let` or a parameter holding a helper whose body is one expression, which
captures nothing and is not trusted, called in the query's own clauses, is
that helper and answers as its own name does: with `L` bound to
`(fn [x] (+ x U))` and `U` a global of another length than the table,
`(L v)` is the `length` error `(h v)` raises with `h` bound to the same
helper, where `L` was called once per row and gave a list per row; with a
vector of the table's length it is matched to the rows, as the own name
does. Beside an aggregate, `(L 5)` is one value. A helper so held that
folds its argument, or takes `at` of it at one index, is one value of the
(kept) column in a keyless select, `[23]` for `(L i)` with `L` holding
`(fn [z] (fold + z))`, as its own name is, where the fold of one cell
raised `type` and `at` gave the value in every row
([#2774](https://github.com/RayforceDB/rayforce/issues/2774)). So it is whatever else the
frame binds, a `let` before `L` in the same `do` or an outer one included
([#2750](https://github.com/RayforceDB/rayforce/issues/2750)). A column of
the table named like the local does not hide it: the local wins, as the
evaluator reads the name, and answers as it does without the column, with
or without `by:` ([#2728](https://github.com/RayforceDB/rayforce/issues/2728)).
With a column `L` beside a `let` `L` holding `(fn [x] (+ x (til 6)))`,
`(L v)` is the vector once, matched to the rows, where it was called once
per row and gave a list per row, and under `by:` a helper's statement with
an effect runs as often as without the column, where it ran once per group.

Called in a lambda written in the query, at any depth, such a local is that
helper too, and the lambda answers as it does calling the helper by its own
name ([#2767](https://github.com/RayforceDB/rayforce/issues/2767)): with
`L` holding `(fn [z] (fold + z))`, `((fn [x] (- x (L x))) i)` reads the
whole column, as the lambda calling a global bound to the helper does,
where the fold of one cell raised `type`; with `L` holding `(fn [z] 0 (sum z))` under
`by:`, it reads each group's sum, where it read the whole table's; with `L`
holding `(fn [z] (reverse z))`, `((fn [x] ((fn [w] (L w)) x)) v)` under
`by:` reverses each group, where it reversed the whole column and split it.
A helper's statement with an effect runs as often as the own name's. A
name the lambda binds itself, as a parameter or a `let`, or one a lambda
written around it binds, is its own, whatever a local of the query holds.

In a query (`where:`, an output, `update` or `by:`) the direct call's
value is then read by the query's own rules: a list mixing strings and
symbols is a set of symbols to `in`, each string the symbol it spells
([string comparisons](../language/math.md),
[#1936](https://github.com/RayforceDB/rayforce/issues/1936)). So
`(in y (concat (as 'STR y) (as 'SYM s)))` is true for every row whose
symbol is spelled by a string of the list, as a filter and as an output,
where the direct call outside a query compares a symbol with a string as
unequal.

```lisp
(set t (table [y k] (list ['ab 'c 'de] [1 1 2])))
(select {r: (concat y "x") from: t})                   ; type
(at (select {r: (concat y 'x) from: t}) 'r)            ; ['ab 'c 'de 'x]
(select {r: (concat y 'x) k: k from: t})               ; length
(update {r: (concat y (if (> k 0) y y)) from: t})      ; length
(at (select {r: ((fn [p q] (concat p q)) y 'x) from: t by: k}) 'r)
                                                       ; (list ['ab 'c 'x] ['de 'x])
```

Names join row by row through strings, in every part of a query:

```lisp
(at (select {r: (as 'SYM (concat (as 'STR y) "x")) from: t}) 'r)   ; ['abx 'cx 'dex]
(update {r: (as 'SYM (concat (as 'STR y) "x")) from: t})
(select {from: t where: (in (as 'SYM (concat (as 'STR y) "x")) ['cx])})
(select {n: (count k) by: {g: (as 'SYM (concat (as 'STR y) "x"))} from: t})
```

### Joining a column with `str-join`

In a query `str-join` of a column joins the whole column into one text, as
the direct call on the column does: it is one value, like an aggregate. A
select gives one row of it, or the same text on every row beside a row
output; under `by:` each group joins its own rows; under a `where:` the rows
it keeps; and over no rows it is `""`, the direct call's answer on an empty
column. An update writes the text to every row it updates. A call around
the joined text, a helper's included, gives what the same call around an
aggregate gives: one row in a keyless select, the value on every row beside
a row output, the rows a `where:` keeps, and over no rows the call of `""`.
A helper or a lambda written in place whose body joins a column, alone or
inside another call, answers as its body written in place, in a call around
it and in an arm of a select's `if` too: with `u` bound to
`(fn [x] (upper (str-join x "-")))`, `(select {r: (u s) from: t})` gives one
row. A builtin that calls a function it is given, such as `apply`, passes
the text whole, as one value.
A column of string lists raises `type`, as the direct call does, and so does
a column given as the delimiter ([#2120](https://github.com/RayforceDB/rayforce/issues/2120)).

```lisp
(set t (table [g s l] (list ['u 'u 'v] (list "ax" "b" "c") (list ["a" "b"] ["c"] ["d" "e"]))))
(at (select {r: (str-join s "-") from: t}) 'r)          ; ["ax-b-c"]
(at (select {r: (str-join s "-") from: t by: g}) 'r)    ; ["ax-b" "c"]
(at (update {r: (str-join s "-") from: t}) 'r)          ; ["ax-b-c" "ax-b-c" "ax-b-c"]
(select {r: (str-join l "-") from: t})                  ; type error
```

To join each cell on its own, a list column's strings for instance, map
over the column:

```lisp
(at (select {r: (map (fn [x] (str-join x "-")) l) from: t}) 'r)   ; ["a-b" "c" "d-e"]
```

In an arm of an `if` the join reads the same rows, as an aggregate in that
arm does, in a select and in an update, written inline, through a helper or
as a lambda written in place: `(if (> k 1) (str-join s "-") "z")` writes
`"z"` or the whole table's join, under a `where:` the kept rows' join, and
under `by:` each group's own ([#2168](https://github.com/RayforceDB/rayforce/issues/2168)).

```lisp
(set t (table [k g s] (list [1 2 3] ['u 'u 'v] (list "ax" "b" "c"))))
(at (update {r: (if (> k 1) (str-join s "-") "z") from: t}) 'r)          ; ["z" "ax-b-c" "ax-b-c"]
(at (select {r: (if (> k 1) (str-join s "-") "z") from: t by: g}) 'r)    ; (["z" "ax-b"] ["c"])
```

### Membership of an atom in a column

`(in a c)` with `a` one atom and `c` a column is one value: whether the atom
is among the column's values. As an output of a keyless `select` or of an
`update` it is spread over the rows, as a constant is, however the atom is
written. With a `where:` the membership is taken over the rows the `where:`
keeps, as `(sum n)` reads them, and spread over those rows; `update` writes
it to those rows. `not-in` follows the same rule, and a null atom is a
member of no column for both; `""` against a STR column is a value, not a
null, and is a member when the column holds it. Over a table whose `n` is `[1 2 3]` and `w`
is `[2 9 9]`:

```lisp
(select {r: (in 1 n) from: t})                    ; r: [true true true]
(select {r: (in (at [1] 0) n) from: t})           ; r: [true true true]
(select {r: (in 1 n) from: t where: (> n 1)})     ; r: [false false]
(update {r: (in 1 n) from: t where: (> n 1)})     ; r: [false false false]
(select {r: (not-in 5 n) from: t})                ; r: [true true true]
(select {r: (in (min n) w) from: t where: (> n 1)})  ; r: [false false]
```

The atom is the value the query gives it as an output of its own. One that
holds an aggregate is taken over the kept rows: `(min n)` under
`where: (> n 1)` is `2`, which is not among the kept rows' `w`, `[9 9]`,
just as `(in 2 w)` there is false; `(sum c)` with `c` bound to `2` is `6`
over three rows, as [Aggregate sources](#aggregate-sources) says.
Any other atom (a literal, a name, `(at [1] 0)`, a lambda's value) is
evaluated once per keyless query, so a lambda with an effect runs once, not
once per row, even when no row is kept. Under `by:` a helper whose
statements before its value have the effect, `(fn [] (set cnt (+ cnt 1)) 1)`,
runs them once for the query, as they run written in place
([#2126](https://github.com/RayforceDB/rayforce/issues/2126)); any other
runs as before. An
expression that reads a row's cell outside
an aggregate, `(in (+ n 0) w)`, is no one atom: it is compared row by row as
before. An atom written as a `do` of one statement is that statement:
`(in (do (hf n)) n)` answers as `(in (hf n) n)` does, a helper call there
written in place as it is without the `do`
([#2252](https://github.com/RayforceDB/rayforce/issues/2252)).

Beside an aggregate it is one value as a constant is, so the select is one
row: `{r: (in 1 n) s: (sum n)}` gives `[true]` and `[6]`, as
`{r: 5 s: (sum n)}` gives `[5]` and `[6]`. Inside another call it is that
one value: `(count (in 1 n))` is `1`, as the count of any atom is, and
`(sum (in 1 n))` is `3`, `true` spread over three rows. Under `by:` each
group answers with its own rows (`[true false]` over groups `a` = `[1 3]`
and `b` = `[2]`). So does an aggregate of it, the direct call over each
group's rows, on every spelling (written in place, a lambda, a helper with
or without parameters, and `in` or `not-in` called through a `let` or a
parameter that holds it, which raised `type` or `length` until 2026-12,
[#2725](https://github.com/RayforceDB/rayforce/issues/2725), a local
beside a column of its name included: the local wins,
[#2728](https://github.com/RayforceDB/rayforce/issues/2728)) and in a
select and an `update` alike: a builtin
aggregate reads the group's one value as one row, in the type it gives over
any other argument, so `(sum (in 1 n))` is `[1 0]` and `(count (in 1 n))`
is `[1 1]`, and a user aggregate is called with the value itself, `false`
or `true`; an `update` writes each group's value to its rows
([#2238](https://github.com/RayforceDB/rayforce/issues/2238)). The same holds over parted and splayed tables. An aggregate that pairs
the membership with another argument, `wavg`, `wsum`, `cov`, `scov` or
`pearson_corr`, or counts it, `top` and `bot`, raises `type`, as the direct
call does for one boolean, keyless and under `by:`, in a select and an
`update`, on every spelling of the membership, where the query reads a row
(over no rows it answers as before); an `update` under `by:` with
an atom it does not read ahead, an `if`, takes each group's call, which
raises `length` for `wavg` and `wsum`
([#2296](https://github.com/RayforceDB/rayforce/issues/2296)). The column
on the left, `(in n [1 5])`, is one answer per row as before, and so is `in`
used as a `where:` filter
([#2008](https://github.com/RayforceDB/rayforce/issues/2008)). A column
tested against a column, `(in n w)`, is one answer per row against the set
of `w` the query reads: under `by:` each group's own `w`, in a select and an
`update` alike, written alone or inside an aggregate, as the direct call
over the group's rows gives it, so a value of `n` that only another group's
`w` holds is not a member. `find` of a column's rows in a column,
`(find w n)`, looks each row up in the same `w`: under `by:` the group's,
an index into the group's rows. A helper of one statement is written in
place by the planner and answers as its body written there:
`(fn [a b] (* (in a b) (deltas a)))` tests each group's rows and runs its
`deltas` over the whole table, as the inline expression does. A helper of
several statements, or a lambda written in place, whose body is
straight-line (lets of expressions and expressions built of builtin calls,
its parameters, free names, values written in place and calls of other
such helpers) answers as the direct call over each group's rows when its
`in`, `not-in` or `find` tests rows it reads in rows it reads: a parameter
given a column's rows, or a free name that is a column of the query's
table; a global or a value written in place is the same set for every
group. A `do` in such a body runs its statements in order, and an `if`
runs its test and may run each arm: a membership of rows in rows in either
makes the call per group, as the `do` or `if` written in place is, and a
name a `let` in code that may not run binds keeps its class only where
both ways agree. A helper with any other control flow (`and`, `or`,
`while`, `times`, `try`, `set`), or one that calls a lambda through `map`
and its kin, keeps its call over the whole table, as before: a known
limitation. Each group's `in`, `not-in` or `find` of one column in another
of the same type, alone, under an aggregate or through a helper that only
renames its parameters, is one pass over the groups' rows, not one call
per group. A null there is in no set and not in one either, as on every
query route ([#2283](https://github.com/RayforceDB/rayforce/issues/2283));
`find` finds a null where the group's rows hold one. The builtin is
judged by the function its head holds, whatever the spelling: its own name,
a global alias, or a `let` or a parameter holding it, `(do (let f not-in)
(select {s: (sum (f x w)) from: T by: g}))`, answers as `(not-in x w)`
written there, and so does a `let` that rebinds the name of another, `(do
(let in not-in) ...)`. Until 2026-12 a `let` or a parameter tested each
group's rows against the whole table's
([#2720](https://github.com/RayforceDB/rayforce/issues/2720)). A local
beside a column of its name is the local, as the evaluator reads the name
everywhere else: `(do (let f in) (select {s: (f x w) from: TF by: g}))`
with a column `f` in `TF` tests each group's rows, where the query took the
column to hide the local and the call tested the whole table's
([#2728](https://github.com/RayforceDB/rayforce/issues/2728)).
An `update` with `where:` and no `by:` reads the membership over the whole
table and writes it to the kept rows, with or without a helper beside it,
unless an aggregate beside it makes the expression read the kept rows only.

In a select without `by:`, an output that is the membership of an atom in
an earlier output, `{a: (cs n) r: (in 2 a)}`, reads the value the select
gave `a`: `a` is evaluated once, so a helper's effect in it runs once, and
`r` is the membership in the `a` shown, spread over the rows, as the
direct call on that value gives. This holds for `in` and `not-in` written
as the whole output, with no `take:`, `asc:`, `desc:` or `nearest:`, and
when no later output names `r`, anywhere in it (a list, a dict literal, a
nested select), or runs code that could read it (a lambda or a helper); a null atom is still a member of nothing.
Other shapes, and such outputs past the sixteenth in one select, evaluate
`a` again for the membership, as before
([#2297](https://github.com/RayforceDB/rayforce/issues/2297)).

In a select without `by:`, a column tested against a column, `(in x w)` or
`(not-in x w)`, reads its set from the rows the `where:` keeps: each kept
row's `x` is tested against the kept rows' `w`, as `(sum w)` reads them,
written alone, inside an aggregate or another call, beside an output the
select reads row by row, and over a parted table. Before, under a `where:`
the kept rows were tested against the whole column, beside such an output
each row's cell against its own cell of `w`, and an aggregate over a parted
table against each partition's `w`; under an `and`, an `or` or an `if` arm
beside such an output it still is, as a whole-column verb there is read row
by row. A set computed from the columns is read the same way, at the kept
rows: a running function in it, `(in x (sums w))`, runs over the whole
table, as [under `where:`](#running-functions-under-where) everywhere, so
its set is the whole table's running values at the kept rows, not the
running values of the kept rows. A set that is no value per row is taken
whole, of any length, as the direct call takes it: a vector written in
place, a global, or a value computed from them or from an aggregate, such as
`(+ W (sum w))`, whose aggregate reads the kept rows as `(sum w)` does. The `where:` itself, and an `update` with
`where:`, read the set over the whole table. Each row is tested as the
query tests it: a null `x` is a member of no set, one holding a null
included, where the bare `in` finds a null in a set that holds one:

```lisp
(set T (table [w x g] (list [1.0 2.5 3.0 0.5 1.5 2.0] [2.5 9.0 1.0 0.5 3.0 7.0] [0 0 1 1 2 2])))
(at (select {r: (in x w) from: T where: (> g 0)}) 'r)   ; [false true true false]
(at (update {r: (in x w) from: T where: (> g 0)}) 'r)   ; [false false true true true false]
```

Under `by:` an atom written as a cast, a quoted form or a call of pure
builtins that are no aggregates, such as `(as 'I32 1)`, `(quote q)` or
`(+ 0 1)`, is the atom its value is: an `update` writes
`(- 10 (sum (in (as 'I32 1) n)))` as `(- 10 (sum (in 1 n)))`, `9` to the
rows of `a` and `10` to the row of `b`, not 10 less the count of the
group's rows ([#2287](https://github.com/RayforceDB/rayforce/issues/2287)).
An atom with an effect, one an aggregate gives, or one through `eval` or a
recursive helper keeps the reading it had. `percentile` and `quantile` with
a literal probability, `(percentile (in 1 n) 50)`, read the membership as
one row in the same way, `[1.0 0.0]`, as they already did with a
probability given by a name or a call, when the query has rows to read:
over no rows, or a `where:` that keeps none, they answer as written and
their column keeps the type it has. Under a `where:` with an effect, such
as one calling a helper that sets a global, they keep the answer they had:
the call as written. `wavg`, `wsum`, `top` and `bot` of a
membership, and the atoms in them, answer as they did
([#2296](https://github.com/RayforceDB/rayforce/issues/2296)). A membership over a constant set, `(in 3 [1 2 3])`,
reads no column: it is a constant, and its aggregate is the constant's,
`(sum (in 3 [1 2 3]))` under `by:` is `true` spread over each group's rows,
`[2 1]`, as `(sum true)` is.

The rule is taken by `in`, `not-in` and any global name bound directly to
either, `(set myin in)`, inside a function too. Such a name is judged by the
function it holds, so it answers as `in` or `not-in` written by name,
beside any other output and under `by:` and `where:`, over a table with no
column named `in` or `not-in`
([#2065](https://github.com/RayforceDB/rayforce/issues/2065)). So does a
name a function's parameter or a `let` binds to `in` or `not-in`, over a
table with no column of that name or of the builtin's: `(do (let f in)
(select {r: (f 1 n) from: t}))` is `(in 1 n)`, one value over the kept
rows; until 2026-12 it was read row by row, each row's `n` a set of one
([#2723](https://github.com/RayforceDB/rayforce/issues/2723)). A dict path
that holds it (`ns.f` with `ns` a dict) keeps the answer as before: a
written atom gives one row and a computed one is compared with each row in
a select, and an update writes the whole column's answer. Inside a query a column hides a
global of the same name, so a global alias named like a column of the
queried table is that column, not `in`: with a column `s` and
`(set s in)`, `(s n [1 2])` and `(s 'x n)` call the column, a `type` error
as `(s 0)` is, alone, beside other outputs, under `by:` and in an update
alike. `in` and `not-in` themselves are builtins, which a column of their
name does not hide as a call's head, as it does not hide `+`: over a table
with a column named `in`, `(in 1 n)` is the membership in a keyless select,
an update, a `where:` and under `by:`
([#2072](https://github.com/RayforceDB/rayforce/issues/2072)).

A call of a lambda written in place whose body calls `in` or `not-in`
answers as the body written with each parameter replaced by its argument,
its twin, errors included, when the call is one the query can write as
that twin without changing what any name means or how often anything with
an effect runs
([#2054](https://github.com/RayforceDB/rayforce/issues/2054)):
`((fn [v] (in v s)) 'x)` answers as `(in 'x s)`, `[true true true]`, alone,
beside other outputs, as an output of a query with a `where:` (over the
rows it keeps) and in an update, over in-memory,
parted and empty tables, at top level and inside a function. A parameter
named like a column is the parameter, `((fn [s] (in s s)) 'q)` answers as
`(in 'q 'q)`, and any other name in the body is read as the query reads it
in place: a column before a global. A computed head that gives such a
lambda with nothing captured is that lambda written in place (see the
computed heads above), so with `L` holding `(fn [v] (in v s))`,
`((at L 0) 'x)` answers as `(in 'x s)` too. The call is taken when:

- the lambda has one body, distinct parameters and as many arguments as
  parameters, and no argument has an effect (it may read a column, a row, an aggregate or a
  global);
- at most one argument may raise (any but a constant, a quoted form or a
  name the query binds), and the body reads it on every path before
  anything else that may raise: the call evaluates its arguments first, the
  twin each where it is read, so `((fn [v w] (in v s)) 'x (raise "boom"))`
  raises as before, its `w` unread;
- every call in the body is headed by a builtin that no parameter, column
  or local of the same name hides, and none of them binds a name, runs
  statements or nests a query (`let`, `do`, `fn`, `select`);
- no other name in the body is bound by a local of the enclosing function,
  and the body names no `self` and no dotted path;
- it is an output of a keyless `select` or of an `update`; the query is
  run again with the twins over the table its `from:` gave, so the `from:`,
  a nested query or one with an effect, is evaluated once.

The call's errors are its twin's: where the twin raises nothing, as over
no rows in an update or under a `where:` that keeps none,
`((fn [v] (if (in v s) 1 0)) (+ 'a 1))` raises nothing either, though the
argument alone would raise.

Every other call keeps its answer as before: an argument with an effect
(once per row in a select, `[true false false]` for
`((fn [v] (in v s)) (do (set cnt (+ cnt 1)) 'x))`), a body with a `let`,
an effect or several statements, a twin with an effect of its own
(`rand` in the body), two parameters of one name, a nested lambda, a name
the enclosing function binds, an argument that may raise and that the body
does not read on every path first (or two such), a lambda inside a
`where:`, any call under `by:`, and a computed head that holds a lambda
literal, `((first (list (fn [v] (in v s)))) 'x)`. A call of a helper bound
to a name is taken too, as below.

A call of a lambda written in place inside the atom of `in` or `not-in`,
its first argument, is taken in the same class and written as its twin
([#2063](https://github.com/RayforceDB/rayforce/issues/2063)):
`(in ((fn [z] z) 1) n)` answers as `(in 1 n)`, `[true true true]`, and
`(in ((fn [] 1)) n)` too, as a named helper's call `(in (id 1) n)` already
did. Its errors are its twin's, as above. A call whose body or argument has an effect, an argument that may
raise and is not read first on every path, a body with a `let`, a
computed head that holds a lambda literal, `((first (list (fn [z] z))) 1)`,
and a lambda in the column's place keep their answers. A computed head
that gives a lambda with nothing captured is that lambda written in place,
as above: with `L` holding `(fn [z] z)`, `(in ((at L 0) 1) n)` answers as
`(in 1 n)`.

A call of a global lambda by its name, and `apply` of a lambda to two atoms
written as such, which calls it once, are taken in the same class, in both
places ([#2062](https://github.com/RayforceDB/rayforce/issues/2062)): with
`(set g (fn [v] (in v s)))`, `(g 'x)` answers as `(in 'x s)`, under a
`where:` too, and so does `(apply (fn [v w] (in v s)) 'x 1)`, through a
lambda written in place or by name, and through any name bound to `apply`.
The names are judged by the functions they hold when the query runs: a
name rebound to another function answers as that function, and a column or
a local of the same name hides the global. Every other name in a global
lambda's body is a column of the table or a bound global. A `do` of
several forms in `apply`'s argument runs once before the query, as before,
and the call is then `apply` over its value. A global lambda a body calls
by its name is written in place in the twin, in the same class
([#2160](https://github.com/RayforceDB/rayforce/issues/2160)): with
`(set g2 (fn [v] (g v)))`, `(g2 'x)`, `((fn [v] (g v)) 'x)` and `apply` of
a lambda calling `g` answer as `(in 'x s)`, while a chain of calls is at
most eight lambdas long, the query reaches at most eight distinct lambdas
through one call, and the helpers written in place add at most 512 forms to
the twin; past those limits the call keeps its answer. How deep the atom or a lambda's
body nests changes no answer
([#2176](https://github.com/RayforceDB/rayforce/issues/2176)); a constant atom from
about 505 nested calls or 64 nested `do`s, and an aggregate from about 505 nested
calls of a helper or a lambda, raise `limit`. The depth can still matter for a
lambda or a helper called around `in` in an update with `where:` or under `by:`, and
where helper calls nested in one another, written in place, pass 256 forms in an
atom or 1,024 outside one: such a call is left as written. Beside a column an atom of
aggregates answers as without that column: over `n` `[2 1 3]`,
`(select {a: n r: (in (first (asc n)) n) from: t})` gives `[true true true]` for `r`, as
without `a: n` ([#2252](https://github.com/RayforceDB/rayforce/issues/2252)); one that
has an effect or runs a lambda that is not written in place keeps its answer. So does a
collection of another length than the rows, the membership of an atom in it being one value:
over `s` `['q 'q 'z 'q]`, `(select {w: b r: (in 'q (distinct s)) from: T})` gives
`[true true true true]` for `r`, as without `w: b`, where it raised `length`
([#2386](https://github.com/RayforceDB/rayforce/issues/2386)). One that raises
alone raises that error beside the outputs too, as the direct call does:
beside `w: b`, `(in 'q (where (in 'q (distinct s))))` raises `type`, over
rows and over none, where it raised `length` over rows and answered an
empty column over none
([#2469](https://github.com/RayforceDB/rayforce/issues/2469)).
A closure, a lambda that captures values of the function that made it, is not
written as its body: it is called once over the rows, as the direct call
([Closures](#closures),
[#2312](https://github.com/RayforceDB/rayforce/issues/2312)). With
`(set ca ((fn [a] (fn [x] (+ a (count (filter x (in x [1 3])))))) 0))`,
`(count (ca i))` over `i` `[3 1 4 1]` is 1, as `(count (ca [3 1 4 1]))` is.
These keep their answers too: a lambda made inside a
query, a helper reaching one of these through another, recursion and mutual
recursion, a body with a `let` or an effect, a
body naming a local of the function the query is written in, an argument
with an effect in a call by name, `apply` of `in` or of `not-in` itself,
and `apply` to anything but two atoms written as such: a column, a vector,
an enlisted aggregate, a string.

### Filtering with `where:`

When `select` folds a comparison of two non-null I64 constants, it compares
the integers exactly. For example, `(> 9007199254740993 9007199254740992)`
now returns `true`, so an `if` guarded by it takes the first arm. Earlier
versions rounded both integers to the same F64 value and took the second
arm. If you relied on that rounding, cast both operands to F64 explicitly
with `(as 'f64 x)` before comparing them.

Two timestamps compare at nanosecond precision in projections and `where:`,
even when both are constants. For example, with `T0` at midnight on
2024-01-01 and `T1` one nanosecond later, `(if (> T1 T0) x 7)` returns
the column `x` and `where: (> T1 T0)` keeps every row. Earlier versions
could round the timestamps to the same value and select the other arm
or drop every row. For coarser comparisons, truncate both timestamps
to the intended precision before comparing them.

A filter can return every column of a table, including tables wider than 256 columns. With `take: 2` it returns the first two matching rows with the same columns. The [CSV reader](../namespaces/csv.md) has its own 256-column import limit.

The `where:` clause accepts any predicate expression. Predicates are pushed down through the DAG for early elimination of rows:

```lisp
(select {from: t where: (> price 200)})
; sym  price volume
; ---  ----- ------
; GOOG   280    400
; MSFT   420    900
```

Combine multiple conditions:

```lisp
(select {from: t where: (and (> price 100) (< volume 600))})
; sym  price volume
; ---  ----- ------
; AAPL   150    500
; GOOG   280    400
```

The predicate itself must give a boolean mask (or a scalar truth value): a
numeric column alone, `where: volume`, is a `type` error. Inside `and` and
`or`, though, an operand is read by its truth value, as outside a query, so
`where: (and volume (> price 100))` keeps the rows with a non-zero, non-null
volume. Comparisons take the operand types they take outside a query
([Comparison](../language/math.md#comparison)): `where: (> date 8000)` over
a `DATE` column is a `type` error; compare with a date, `(> date 2021.11.26)`.

An `or` of `==` on one column against literals of its own type,
`(or (== sym 'AAPL) (== sym 'MSFT) ...)`, nested or written as one `or`, is
planned as that column's `in`, `(in sym ['AAPL 'MSFT ...])`: the column is
read once, however many values there are. This covers integer, temporal and
symbol columns. It does not cover an `or` over different columns, a float
column, a null literal, or a literal symbol that names a column (which reads
that column). Those keep the `or`, with the same rows.

The `count` of a select of `from:` and `where:` alone,
`(count (select {from: t where: (> price 200)}))`, is the number of rows
the select keeps, and raises the error the select raises. A `where:` with
an effect, such as `(do (set n (+ n 1)) (> price 200))`, is read the way
the select reads it, and its effect runs once. So when such a `where:` holds
an `if` whose arm gives a cell of a LIST column that the `if` cannot hold,
the select raises `type`, and its count now raises `type` too; before, the
count answered
([#2336](https://github.com/RayforceDB/rayforce/issues/2336)).

### Running functions under `where:`

A running, moving or shift function in a projection (`sums`, `deltas`,
`msum`, `lag` and the rest) runs over the whole table, rows the `where:`
drops included, and the query then keeps the `where:` rows. An aggregate
nested inside such a function sees the whole table too; an aggregate on its
own sees the surviving rows:

```lisp
(set r (table [name room score] (list ['Ann 'Bob 'Cid 'Dan] ['A 'B 'A 'B] [60 20 45 35])))
(select {s: (sums score) from: r where: (== room 'A)})                 ; s: [60 125]
(select {s: (avg score) from: r where: (== room 'A)})                  ; s: [52.5]
(select {s: (sums (- score (avg score))) from: r where: (== room 'A)}) ; s: [20.0 5.0]
```

In the last query `avg` averages all four rows (40), the running sum of
`20 -20 5 -5` is `20 0 5 0`, and rows A keep `20` and `5`. A select used as
`from:` establishes its own input, so to run over the surviving rows only,
select them first:

```lisp
(set a (select {from: r where: (== room 'A)}))
(select {s: (sums score) from: a})                 ; s: [60 105]
(select {s: (sums (- score (avg score))) from: a}) ; s: [7.5 0.0]
```

`scan`, `scan-left` and `scan-right` of a column, named as it stands, in a
select without `by:` are such running calls: the direct call over the whole
column, one value per row, whatever the function (a builtin, a named helper
or one written in place, whose parameters hide the columns of their names)
and with or without an initial value, alone, beside a literal such as
`k: 7` or beside a row output. Over `v` `[1 2 3]`, `(scan + v)` is
`[1 3 6]`, `(scan-right + v)` `[6 5 3]`, and with `where: (> v 1)`
`(scan + v)` is `[3 6]`, the whole column's running sum at the kept rows,
as `(sums v)` there. Before, such a scan was called row by row with one
cell and raised `type`
([#3423](https://github.com/RayforceDB/rayforce/issues/3423)). Only the
column's own name is read so: a collection computed from it, even
`(scan + (+ v 0))`, is still made and scanned row by row, and raises
`type`. Write the column itself, or compute the collection in an output of
a select used as `from:`.

The function runs as the direct call over the whole column runs it, once
per element, rows the `where:` drops included: a function that counts its
calls is called twice there, with `1 2` and `3 3`. Its first error is the
select's, with or without an effect, and it is not called again. Without
`where:` the scan runs in its output's turn; under `where:` a scan whose
function has an effect runs ahead of the outputs, so it is read this way
only when it is an output on its own, the `where:` has no effect, and every
output before it is a literal, a column or such a scan; an error of the
`where:` comes first. A scan in an `if` arm no row takes is not called.

For the scan of the kept rows alone, `[2 5]` with one call, select them
first:

```lisp
(set t (table [v] (list [1 2 3])))
(select {s: (scan + v) from: t where: (> v 1)})                    ; s: [3 6]
(select {s: (scan + v) from: (select {from: t where: (> v 1)})})   ; s: [2 5]
```

Everything else is read as before: a scan of no column, `(scan + [1 2 3])`,
is that one collection in every row; a collection made per row,
`(scan + (til v))` or `(scan + (list v w))`, is scanned per row; a scan of
a LIST column scans each row's cell; a scan inside an aggregate,
`(count (scan + v))`, is read by the aggregate; and under `by:` without
`where:` the answer is unchanged. Not yet covered: a function that reads a column itself,
`(fn [a b] (+ a b w))`; a scan whose function has an effect inside another
call, `(+ 1 (scan f v))`; and under `where:`, a scan of an earlier output,
`{v: (* v 10) s: (scan + v)}`, or one whose function has an effect after an
output that computes, `{w: (+ v 1) s: (scan f v)}`. These still run row by
row and raise `type`.

Under `by:` and `where:`, such a scan that is an output on its own, with a
function that has no effect, is a running call as `sums` is: the whole
column's fold, rows the `where:` drops included, computed once, then the
kept rows split by group, in the order the groups are first kept. Over `g`
`[1 2 1 2]` and `v` `[1 2 3 4]` with `where: (> v 1)`, `(scan + v)` gives
`[[3 10] [6]]`, the groups' parts of `[1 3 6 10]`, as `(sums v)` does;
`(scan + 100 v)` gives `[[103 110] [106]]`. Before, it folded the kept rows
alone and gave `[[2 9] [5]]`
([#3425](https://github.com/RayforceDB/rayforce/issues/3425)). For that
answer, select the kept rows first:

```lisp
(set t (table [g v] (list [1 2 1 2] [1 2 3 4])))
(select {by: g s: (scan + v) from: t where: (> v 1)})                    ; s: [[3 10] [6]]
(select {by: g s: (scan + v) from: (select {from: t where: (> v 1)})})   ; s: [[2 9] [5]]
```

A function with an effect, a scan inside another call or an aggregate,
`(sum (scan + v))`, and a grouped select without `where:` read the rows as
before.

A helper whose one statement is a running call over its parameters is that
running call, named or written in place: `((fn [x] (prior - x)) score)` and
`(pm score)` with `pm` set to `(fn [x] (prior - x))` give what
`(prior - score)` gives, under `where:` too
([#2167](https://github.com/RayforceDB/rayforce/issues/2167); before, the one
written in place ran row by row, and `prior` raised `type`). The running
function is told by what it is, not by its name: with `ms` set to `msum`,
`((fn [x] (ms 2 x)) score)` gives what `(msum 2 score)` gives. Given an
argument that reads no column, the one written in place answers as the
named helper and the call written inline do: `((fn [x] (msum 2 x)) (til 4))`
is `[0 1 3 5]`, and under `where:` the kept rows' part of it, as
`(msum 2 (til 4))` there
([#2186](https://github.com/RayforceDB/rayforce/issues/2186); before, it
ran row by row, a list per row).

`lag` and `lead` of a LIST column run over the whole table the same way,
under `where:` and `by:`, whatever reads them: alone, in an `if` arm, or in
`reverse` or `distinct`. An aggregate of their cells that is no `count`,
`first` or `last`, `(sum (lag l))` for instance, raises `type` as the direct
call does ([#2424](https://github.com/RayforceDB/rayforce/issues/2424),
[#2395](https://github.com/RayforceDB/rayforce/issues/2395); before, under
`where:` they read the kept rows, and such an aggregate gave a value that
changed from run to run).

A running call inside an `if`, an `and` or an `or`
reads the same rows as written outside it, as the direct call over the
column does: the call runs over the whole column, and the `if` then picks
per row between its arms' values. Over `v` `[1 2 4 7 11]`,
`(select {r: (if (> v 2) (prior - v) 0) from: t})` gives `[0 0 2 3 4]` and
`(and (> (count v) 2) (deltas v))` gives `[false true true true true]`, in a
`select`, beside a column, under `where:`, in an `update` and through an
alias of `if` or `and`. Before, a `prior` there raised `type` (in an update
`nyi`), and in an `update` under `where:` a running call under such a form
read only the kept rows, where the same `select` reads the whole column:
`(update {r: (if (> (count (deltas v)) 2) (deltas v) 0) from: t where: (> v
1)})` gives `[0Nl 1 2 3 4]` where it gave `[0Nl 0Nl 2 3 4]`
([#2118](https://github.com/RayforceDB/rayforce/issues/2118)), and in a
`select` under `where:` a `prior` under an `if` on a count read the kept
rows, where `(deltas v)` there reads the whole column: `(select {r: (if (>
(count v) 2) (prior - v) 0) from: t where: (> v 1)})` gives `[1 2 3 4]`
where it gave `[0 2 3 4]`. In an
`update` under `by:`, the call reads each group's rows, inside an `and`, an
`or` or a builtin call around the `if` too: `(update {r: (and (> (count v)
2) (if (> v 2) (prior - v) 0)) from: t by: g})` gives each group's direct
call. An `if` or an `and` held by a parameter or a `let` is known by its
function, as the global is. An `if` that reads no row is one value only
when its value is an atom, however that value is written: beside a column
`(if true 1 0)` spreads `1`, as do `(if true (h) 0)` with `h` bound to
`(fn [] 7)`, `(do 7)` and a global or a parameter holding `'x`, each as
written without the `if`, and `(if true [7] [8])` is the vector `[7]`, as
`[7]` written alone is. A running call in an arm no row takes is read over
the whole column too, as the direct call reads both arms over a vector
condition: over a `SYM` column `s`, `(update {r: (if (> v 100) (sums s) 0)
from: t})` raises `type`, as the `select` and the direct call do, where it
gave `[0 0 0 0 0]`; an arm a literal condition never takes, `(if false
(sums s) 0)`, is not read. An arm with an effect is not read so: no row
takes it, so it is not run, `(if (> v 100) (do (set c 1) (sums s)) 0)` leaving
`c` unchanged.
Not yet covered
([#2153](https://github.com/RayforceDB/rayforce/issues/2153)): in an
`update` under `where:`, a helper or a lambda written in place whose body
holds `prior`, a windowed call (`msum`, `mavg`, ...), an alias of `deltas`
or `prior`, or a `let` beside a `prior`, is not written in place, so its
running call reads only the kept rows. In a `select` without `by:`, a
helper or a lambda written in place whose value holds a `prior` under an
`if` is written in place and answers as the direct call:
`(select {r: (hn v) from: t})` with `hn` bound to `(fn [x] (if (> (count x) 2)
(prior - x) 0))` gives `[0 1 2 3 4]`, as `(hn v)` over the column does
([#2236](https://github.com/RayforceDB/rayforce/issues/2236)). One with a
`let` or a statement before its value, a `prior` under an `and` or an `or`,
or an `if` whose condition reads each row, answers so too in a `select`
without `where:` and `by:`, its statements run once, as the form written in
place and the direct call answer: `(select {r: (ha v) from: t})` with `ha`
bound to `(fn [x] (and (> (count x) 2) (prior - x)))` gives `[false true
true true true]`, and `(select {r: (hv v) from: t})` with `hv` bound to `(fn
[x] (if (> x 2) (prior - x) 0))` gives `[0 0 2 3 4]`. Before, such a call
was evaluated row by row, where the `prior` saw one cell: `[false false
false false false]` and `type`. An atom it gives is spread over the rows.
Under `where:`, where the form written in place reads the whole table and
the direct call the kept rows, such a call keeps its route and is evaluated
row by row, unless the planner leaves it as written (as a statement with
an effect makes it) and its `if`'s first condition aggregates
its argument, `(> (count x) 2)`: then it is the direct call over the kept
rows, called once
([#2335](https://github.com/RayforceDB/rayforce/issues/2335)); in an
`update` and under `by:` it answers as the direct call.

The [whole-column verbs](#whole-column-projections) (`distinct`, `asc`,
`desc`, `reverse`, `iasc`, `idesc`, `rank`, `xrank`, `rotate`, `take`, `drop`,
`where`, `filter`, `raze`) are different: they see the surviving rows only, and under `by:` each
group's surviving rows. An aggregate of one, `(sum (filter i c))` by `g`,
aggregates what the verb gives over the group's rows: the group's values of
`i` where `c` holds, `count`, `distinct` and the other aggregates included
(#1803).

So does every other expression of an output that reads a column whole:
`fold` over a column (`fold-left`, `fold-right` and `fold-while` too, and a
helper that folds), `at` of a column at any index (a constant, a vector or
a column of indexes), and an aggregate inside a call such as
`(til (count v))`. What "the rows" are depends on the route:

- under `by:`, the group's rows: `(- v (fold + v))` subtracts each group's
  own total, `(- v (at v 0))` each group's first value, `(at v i)` indexes
  within the group, and `(til (count v))` counts each group;
- keyless, every row the `where:` keeps (all rows without one):
  `(fold + v)` is the sum of the kept rows, one value as an aggregate is,
  and so is an expression built from such values, `(+ (fold + v) 1)`;
  a named helper whose body folds but whose value is still the rows, as
  `(fn [x] (- x (fold + x)))` or one returning a name a nested `let` binds,
  gives the column its direct call gives, never one cell holding that
  vector, and so does the same lambda written in place ([#2497](https://github.com/RayforceDB/rayforce/issues/2497));
  after an output that keeps the rows, `{a: v r: (h v)}`, such a helper
  whose value is a typed vector exactly as long as the kept rows gives
  that column too, as it does written first, `{r: (h v) a: v}`, so the
  length decides; a list, a value of another length, and one beside an
  output of another length are one cell in each row, as before; the same
  lambda written in place after such an output, `((fn [x] (at T2 'b)) v)`,
  answers as the named helper there ([#2214](https://github.com/RayforceDB/rayforce/issues/2214)),
  while written first or alone it is the body written in the query, one
  cell in each row, as before, and so is one with statements before its
  value that the query writes as a `do` first, `(fn [x] (let q T2) (at q 'b))`,
  and one whose body holds a query of its own: that body is query text,
  whose names the nested query reads as the outer query reads them, where
  a named helper's body reads them in its own scope;
  in a named helper's body a dotted name that reads members is the `at` it
  spells, so `(fn [x] (let q T2) (+ x q.a))` gives the column its direct
  call gives, as `(fn [x] (let q T2) (+ x (at q 'a)))` does, and so does
  `(fn [x] (+ x T2.a))` ([#2560](https://github.com/RayforceDB/rayforce/issues/2560)).
  The dotted name is that `at` for the helper's value too, so its column is
  placed as the column beside any other output, one with an effect such as
  `(set n 1)` among them ([#2591](https://github.com/RayforceDB/rayforce/issues/2591)).
  A dotted name reads the container's member first and calls
  a function of that name only when there is no such member, so `P.count`
  over a table with a `count` column is that column.  Such a helper is
  called once too: `(fn [x] (+ x P.count))`, and one whose member is
  named like a parameter or `let` of its body, or is followed by an
  accessor, `(fn [x] (+ x T2.a.neg))` as `(neg (at T2 'a))`, when the
  planner can tell the head's value (a global that neither the helper nor
  a lambda it is written in binds, as a parameter or with a `let` before
  or after the read) and the query's table has no column of the head's
  name
  ([#2574](https://github.com/RayforceDB/rayforce/issues/2574)); a segment
  that is an accessor of the head itself, `d.dd`, keeps the row-by-row
  call;
  over no rows the output has no rows, as before;
- `update` with `by:`, the group, its answer written back to its rows;
  `update` with `where:`, the kept rows, written back to them.

Under `by:` and in an `update` with `where:`, a closure reads the group's rows
or the kept rows, whatever it captures or calls ([Closures](#closures)): with
`(set d ((fn [f] (fn [x] (- x (f x)))) avg))`, `(d v)` by `g` subtracts each
group's own mean ([#2255](https://github.com/RayforceDB/rayforce/issues/2255),
[#2259](https://github.com/RayforceDB/rayforce/issues/2259)).

Each answers what the same expression gives outside the query on those rows'
values, save that a query's `first` and `last` skip nulls, and that an
aggregate of an aggregate of the group is still refused (`(count (til
(count v)))` by `g` raises `domain`). In a `select`, an operand of `and` or
`or` that no group reaches is not checked, as in the `and`/`or` rule
above. After a literal that decides, after operands that decided every
group, or over one group that does not reach it, the operand is left out:
`(and false (> (sum (max x)) 5))` by `k` is `false` for each group, and
`(and (> (max x) 2) (> (sum (max x)) 5))` over one group whose maximum is
`2` is `[false]`. An inner `and` or `or` is read the same way:
`(and (> (max x) 2) (and false (> (sum (max x)) 5)))` is `false` for each
group, and the outer one leaves out an inner one that holds the operand
once every group is decided. Where a group reaches the operand, and over
no group, it is refused as before, and an `update` refuses it everywhere
([#2235](https://github.com/RayforceDB/rayforce/issues/2235)). It is
refused as before, too, where whether a group reaches it is not known from
each group's own values:

- in an output that binds a name with `let` or `set`;
- where an `and` or `or` before the operand gives one value rather than
  one per group, as `(and (> 0 1) ...)`: that one value does not say
  whether it is each group's;
- where an inner `and` or `or` holds the operand and its own earlier
  operands decide only the groups the outer one leaves, as
  `(and (> (max x) 2) (and (<= (max x) 2) (> (sum (max x)) 5)))`: the
  inner one runs over every group's values at once;
- beside the operand in its output, over a group's aggregate: a
  builtin not known to read the groups' values one by one. Known by
  their function object, those that do are the atomic builtins
  (arithmetic, comparison), the aggregates, `and`, `or`, `do`, `not`,
  `as`, `nil?`, the element-wise unaries (`sin`, `signum`, ...), `in`
  and `not-in` (a group's value as the set is read as each group's
  own call reads it), `within` with that value tested, and `apply` of
  one of these. Any other builtin, a running call (`sums`), `within`
  reading that value as its range, `norm`, would read every group's
  value at once, where each group's call reads its own. A builtin over
  values known from the text, `(count (til 3))`, is no such reading.

A helper or a lambda beside the operand, or in a sibling output, is not
refused: it is called as the select calls it without the operand, each
group's own call for one that reads a group's value whole, such as
`(fn [v] (in 4 v))` ([#2138](https://github.com/RayforceDB/rayforce/issues/2138)).
With `f3` bound to `(fn [v] (in 4 v))` and `f6` to `(fn [v] (sum v))`,
`(and (f3 (max x)) (> (f6 (max x)) 5))` over one group whose maximum is
`2` is `[false]`, written in place, by name or as lambdas, and so is
`(and (f5 (max x)) (> (f6 (max x)) 5))` with `f5` bound to
`(fn [v] (> v 2))`. Over every group,
`(+ (as 'I64 (in 4 (max x))) (as 'I64 (and false (> (sum (max x)) 5))))`
is `[0 1 0 0]`, each group's own membership ([#2215](https://github.com/RayforceDB/rayforce/issues/2215)). In a
sibling output, an output that holds no such operand, nothing is judged:
it gives that output's value as the select does without the operand,
`(sums (max x))` the running sum over the groups and a helper's
statements before its value run once, as the rules above say.

Any other error such a select raises is its own, as the same select with
the operand a literal raises it: a sort key that is no output, or a
`take:` that is no count, is that clause's error.

`at` over a vector that is no column is a lookup and reads that vector whole, its index the group's rows:
`(sum (at W i))` reads `W` at the group's `i` (#1492); so is `at` of a
column at an index read from such a vector, `(at v (- (div W 100) 1))`,
which picks rows of the whole column by position. A
`fold` over such a vector as long as the table folds the group's slice of it,
as `sum` sums it: `(fold + W)` by `g` is `(sum W)` by `g` (see Aggregate
sources).

The same holds under `by:`. A running function in a grouped select runs over
the whole table, not over each group, and the groups then take their rows of
what it gave: an aggregate over it aggregates them, and a running output on
its own is that whole-table column split by group. A helper is no different,
whether the planner inlines it or not, named or written in place: a helper
with several statements, or one that passes a builtin as a value, is called
once over the whole columns. A helper runs once per group instead when

- an argument holds an aggregate (`(f i (avg i))`): that aggregate is the
  group's, as it is written inline;
- it has an effect (it prints, sets a global) and is left as written (a
  helper whose statements are written in place as a `do` runs them once,
  [#2074](https://github.com/RayforceDB/rayforce/issues/2074)), so it runs
  as often as before;
- its code uses an aggregate anywhere, in any statement
  (`(fn [x] (let y x) (- y (avg y)))`, `(fn [x] (let n (count x)) (% x n))`),
  or a helper it calls does, or one is passed to it (`(f avg i)`): the
  aggregate is the group's, as `(- i (avg i))` gives it inline;
- its code uses a whole-column verb (`(fn [x] (let y x) (reverse y))`), in
  the same ways: the verb sees each group's surviving rows, as `(reverse i)`
  does inline. These are the verbs above and `rotate`, `xrank`, `xasc`,
  `xdesc`, `group`, `take` and `drop`;
- or its call over the whole table fails or gives anything but one typed
  value per row (a scalar, a LIST). That call is a probe: its cost is paid
  once over the whole table before the helper runs per group.

A running call in the arguments of a helper that runs per group still runs
over the whole table: given `(sums i)`, the reversing helper above reverses
each group's surviving rows of the whole-table `sums`. A running call in the
helper's own body runs with the helper, over the group's rows:
`(fn [x] (let y (sums x)) (reverse y))` and
`(fn [x] (let s (sums x)) (- s (avg s)))` sum each group. The same holds for
a plain output of such a helper: it is the helper over each group's rows.
Over the table `r` above:

```lisp
(select {s: (sums score) from: r by: room})                         ; A: [60 125], B: [80 160]
(select {s: (last (sums score)) from: r by: room})                  ; s: [125 160]
(select {s: (sum (sums score)) from: r by: room where: (> score 30)}) ; s: [185 160]
```

The running sum over all four rows is `60 80 125 160`; room A keeps rows 1
and 3, room B rows 2 and 4. For a running column per group, use `update`
with `by:`, which runs the function over each group's rows:

```lisp
(update {s: (sums score) from: r by: room})   ; s: [60 20 105 55]
```

### Group-by Aggregation

The `by:` clause groups rows by one or more key columns. Aggregation functions are specified as additional key-value pairs in the query dict:

```lisp
(set trades (table [sym side price qty]
    (list [AAPL AAPL GOOG GOOG AAPL]
          [Buy Sell Buy Buy Buy]
          [150 152 280 282 149]
          [100 200 50 75 300])))

; Group by sym, aggregate price and qty
(select {from: trades by: sym
         avg_price: (avg price)
         total_qty: (sum qty)
         n: (count price)})
; sym  avg_price total_qty  n
; ---  --------- ---------  -
; AAPL    150.33       600  3
; GOOG     281.0       125  2
```

A LIST or GUID column can be the only key or part of a composite key,
including when an aggregate evaluates an expression such as
`(sum (eval 'qty))`. The same key values group together as for `(sum qty)`.

Without `asc:` or `desc:`, the order of the groups in a full grouped
result is unspecified: it may depend on the route the engine takes,
the row count, the data, and the number of workers, so the same query can
list its groups in another order on another machine. Sort with `asc:` or
`desc:` when the order matters. An unordered
[`take: N`](#limiting-rows-with-take) with a positive N is the exception: it
returns the first N groups seen, in the order they were first seen.

In a grouped output, code run by `eval` can read a source column even
when only the parsed code names it. An unquoted name reads a lexical
binding first, then the current group's rows after `where:`, then a global.
As in the query's own text, a name in call position stays the builtin of
that name: with a column `sum`, `(eval (parse "(sum v)"))` still sums `v`.
The read happens only if the expression runs. A bare aggregate such as
`(sum (eval (parse "v")))` reads its argument once over the filtered rows
and groups the resulting column just like `(sum v)`. In a per-group
expression such as `(+ 1 (eval VC))`, the selected code and its effects
run once per group, even when the code returns a vector.

For a parsed `take` of a group column, `count` uses the length of the
returned collection. For example, with `v` equal to
`[1 2 3 4]` grouped by `[1 1 2 3]`, set
`(set code (parse "(take v 1)"))`. Both `(count (eval code))` and
`(+ 0 (count (eval code)))` give `[1 1 1]`. Taking zero gives
`[0 0 0]`, and counting a parsed `(concat v v)` gives `[4 2 2]`.

Returning the collection through a local works even if only the parsed
code names the filtered column. Both queries below give `[1 1 1]` for
`r`. Adding `s` does not change which rows the code sees.

```lisp
(set t (table [v w] (list [1 2 3 4 5] [1 1 2 3 4])))
(set c (parse "(do (let z (take v 1)) (+ z 0))"))
(select {r: (count (eval c)) from: t where: (< w 4) by: w})
(select {r: (+ 0 (count (eval c))) s: (sum v) from: t where: (< w 4) by: w})
```

A helper returning `(take x 1)` for argument `x` bound to `v` also
returns the group's collection, including through a nested `eval`. A local
function binding works the same way, as in `(do (let f take) (f v 1))`,
even if a global function has the same name. A preceding global write
such as `(do (set f take) (f v 1))` also uses `take` when no local
binding or column hides `f`. This includes writes in a helper, as in
`(do (change) (f v 1))` with `(set change (fn [] (set f take)))`.
An initializer such as `(let ignored (change))` makes the same write
even if the code never reads `ignored`. A skipped branch makes no write.
The planner can miss a write inside another call's argument, such as
`(id (change))`, or inside a nested `(eval changeQ)`. In those cases
bare and wrapped counts can still differ. Bind the function before
the query or call `take` directly.

A parsed `(take v 1)` can also come from inline `parse` or a lookup
such as `(eval (at codes 0))` or `(eval (get d 'k))`.
Store the parsed expression with `(set d (dict [k] (list code)))`.
A dictionary literal keeps its values unevaluated, so with
`{k: (parse "(take v 1)")}` one `eval` runs `parse` and returns syntax.

Previously the bare count of parsed `(take v 1)` gave `[2 1 1]` and ran
the code once over all filtered rows. It now runs once per surviving
group, including effects in a `do`. The wrapped count and directly
quoted `(take v 1)` already worked this way. Bare count of quoted
`(do (set f take) (f v 1))` with global `f` initially bound to `+`
now also runs per group. Use `(count v)` for group sizes and move
one-time effects outside the query. A grouped count can reuse the syntax of a
literal `parse` between groups. Store parsed code before the query
to avoid repeated parsing or other work to construct the code
([#3256](https://github.com/RayforceDB/rayforce/issues/3256)).

A bare count still reads a column or an elementwise result such as
`(+ v (first V))` once over the filtered rows when `V` is a global
vector. This includes code obtained through `(parse s)` or a lookup,
and predicates such as `(in v [1 2])` and `(within v [1 3])`.
Returning `v` through an identity function such as `((fn [x] x) v)`
keeps it aligned. The same holds for `(if flag v (take v 1))` with
`flag` true and `(if (> 2 1) v (take v 1))`. Under `+ 0` those
row-dependent expressions run once per group.

For the numeric column above, parsed `(sum v)`, `(first (reverse v))`,
`(at v 0)`, `(at (reverse v) 0)` and `(first (map id v))` with
`(set id (fn [x] x))` give the group sizes under both counts. Bare
count evaluates the code once and wrapped count once per group.
Selecting a collection is different. For example, counting the parsed
`(first (list (take v 1) v))` gives `[1 1 1]`.

For a parsed `(take V 1)` with `V` a global vector, both forms run
the code once and give the group sizes. A lexical binding of `v` can
similarly hide the column in `(take v 1)`.
With shadowed names a wrapped count could previously repeat invariant
effects and return the collection length in each group. To repeat that
length, compute it before the query.

Code that cannot read a group's rows is not run per group. When the
query's text fixes the code (a name bound to it, a quoted form or `parse`
of a literal string) and neither the code nor any function or code it
reaches names a column, the call reads no group, so an output with
nothing else to read per group is evaluated once, as before, effects
included: `(+ 1 (eval SB))` with `SB` parsed from `"[1 2 3 4]"` splits
the vector over the groups as `(+ 1 [1 2 3 4])` does. That holds whatever
name reaches `eval` (`(set ev eval)` then `(ev SB)`), written inline as
`(eval (parse "[1 2 3 4]"))`, and however large or deep the code is. A
head the code calls is whatever a lexical binding or the global holds
when it runs. Outside the aggregate rules above, code the text does
not fix, such as `(eval (at codes 0))`, runs once per group.

If no group survives, no effect in parsed code runs. When the text fixes
the code and the code has no effect, however deeply it nests and however
often it evals the same code, the empty column has the type its rows
would give: `(sum (eval VC))` and `(+ 1 (eval EV))` below are I64, also
in a query built with `(list 'sum ...)`. The query's own text is read
whole, however large. Otherwise `count` is I64, `avg`, `dev` and `var`
are F64, and any other output is a LIST. That includes `eval` passed to a
function as in `(map eval codes)`, code too large to read through, and a
function given to `map` or another higher-order builtin that is taken
from a list, held by a lexical binding or runs `eval` itself, as in
`(map (at fs 0) codes)`. Such a function never runs over no group; with
groups it runs as before.
A quoted form is the query's own text: `(count (eval (quote x)))` runs
as `(count x)` does, over no group too.

```lisp
(set t (table [v w keep] (list [2 100 5 7] [1 2 2 1] [1 0 1 1])))
(set EV (parse "(sum v)"))
(at (select {r: (+ (sum w) (eval EV)) from: t where: (== keep 1) by: w asc: w}) 'r)
; [11 7]
```

Group by multiple keys:

```lisp
(select {from: trades by: [sym side]
         total: (sum qty)})
; sym  side total
; ---  ---- -----
; AAPL Buy    400
; AAPL Sell   200
; GOOG Buy    125
```

Under `by:`, an output whose groups each give an atom, all of one type,
is a column of that type, decided from the values: `7`, `(+ 3 4)`, a name
holding 7, `(h7)` with `h7` bound to `(fn [] 7)`, `(do (let y 7) y)` or
`(first x)` are each an `I64` column, alone or beside any other output
([#2163](https://github.com/RayforceDB/rayforce/issues/2163)). Over no
group a computed output stays an empty LIST, as it is not evaluated to
learn a type ([#2011](https://github.com/RayforceDB/rayforce/issues/2011)),
and a literal is the empty column of its type. Groups whose atoms are
numbers of several widths widen to one, as `1` and `1.5` give an `F64`
column; atoms of unrelated types, a symbol and a string, stay a LIST, as
does any output whose groups give vectors:

```lisp
(set t (table [k x] (list [1 1 2 2 2 3] [1 2 3 4 5 6])))
(select {r: (+ 3 4) y: x from: t by: k})        ; r [7 7 7], an I64 column
(select {r: (+ 3 4) from: (take t 0) by: k})    ; r is an empty LIST
(select {r: (take x 1) from: t by: k})          ; r is a LIST of vectors
```

An output that projects a key column as itself (`sym: sym`) is the key
column: it is not repeated after the keys, and the result is exactly the
select without the projections, the same columns and the same rows in the
same order. The keys come first, in `by:` order, wherever the projections
are written, with one key or with several: `{total: (sum qty) sym: sym}
by: sym` gives the columns `sym total`, and `{n: (count qty) k: k}
by: {k: sym}` gives `k n`. A select whose only outputs are key projections
is the select with no outputs. A key projected under another name (`x: sym`)
is an ordinary output containing each group's key values. A computed projection of a key is an
ordinary output.

An output named like a key must be that key. An output that takes the name of
a `by:` key (a key column, or an alias of a by-dict such as `k` in
`by: {k: (+ a 1)}`) but holds anything else, a computed value, an aggregate,
another column or a quoted symbol, is a `domain` error that names the output:
the result would otherwise have two columns of that name, and only the key
could be reached by it. Give the output another name. A key computed without a
name (`by: (+ a 1)`) does not clash: when an output takes the name it would get,
the key is called `key`.
A by-dict that names a key twice (`by: {g: a g: b}`) is a `domain` error that
names the key, ``select: duplicate by: key `g` ``.

```lisp
(select {from: trades by: sym sym: (count qty)})            ; error: domain, output `sym`
(select {from: trades by: [sym side] side: (sum qty)})      ; error: domain, output `side`
(select {from: trades by: {k: sym} k: (sum qty)})           ; error: domain, output `k`
(select {from: trades by: {k: sym k: side} n: (count qty)}) ; error: domain, by: key `k`
(select {from: trades by: sym n: (count qty)})              ; columns sym n
```

```lisp
(select {from: trades by: sym total: (sum qty) sym: sym})   ; columns sym total
(select {from: trades by: [sym side]
         sym: sym side: side total: (sum qty)})   ; columns sym side total
(select {from: trades by: [sym side]
         total: (sum qty) side: side sym: sym})   ; columns sym side total
```

Expressions over aggregates work with any number of keys and with binary aggregates such as `pearson_corr`, `cov`, or `wsum`; the aggregates are computed in the grouping pass and the outer expression once per group:

```lisp
(select {from: trades spread: (- (max price) (min price)) by: {sym: sym venue: venue}})
(select {from: trades r2: (pow (pearson_corr price size) 2) by: {sym: sym}})
```

In a `select`, the outer expression runs once over all the groups' values,
so a vector beside an aggregate there (a global, a parameter or a literal)
is matched element by element to the groups. A vector as long as the groups
is read per group, its first value with the first group. A vector of any
other length is a `length` error: more or fewer values than groups, a
vector as long as the table, a one-value vector, or any non-empty vector
over an empty table. An `and` or an `or` whose operand is such an expression follows
the same rule
([#2137](https://github.com/RayforceDB/rayforce/issues/2137)). Over two
rows each of groups `1`, `2`, `3`, with `x` `[1 2 3 4 5 6]` and `G` `[1 2 3]`:

```lisp
(at (select {r: (+ G (max x)) from: t by: k}) 'r)                    ; [3 6 9]
(at (select {r: (and true (== (+ G (max x)) 6)) from: t by: k}) 'r)  ; [false true false]
(at (select {r: (+ G (max x)) from: t where: (< x 3) by: k}) 'r)     ; error: length, one group
```

An `update` with `by:` whose output a group reads as a `length` error reads
it the same way and writes each group's value to the group's rows:
`(update {r: (+ G (max x)) from: t by: k})` gives `r` `[3 3 6 6 9 9]`. A
vector as long as the source table pairs each row with its own group's
aggregate. For example, replacing `G` with `[1 2 3 4 5 6]` gives
`[3 4 7 8 11 12]`. A one-value vector is spread over every group, and
when every group has as many rows as the vector, the group's direct call
reads it per row ([#2158](https://github.com/RayforceDB/rayforce/issues/2158)).

A `by:` name that reads no column — a lambda parameter or a `let` (which
hides a column of its name), or a global holding a vector — groups by the
values it holds, under its own name. It must hold one value per row of the
table; a key of any other length raises `length`, under a `where:` too (the
key meets the rows the filter keeps):

```lisp
(set t (table [g x] (list [a a b b b c c c c c] (til 10))))
(set K [1 1 1 1 1 2 2 2 2 2])
(select {s: (sum x) by: K from: t})                        ; K [1 2], s [10 35]
((fn [g] (select {s: (sum x) by: g from: t})) K)           ; the same: g is K
(set K3 [1 2 3])
(select {s: (sum x) by: K3 from: t})                       ; error: length
```

A key whose value is one atom is the key of every row: the rows form one
group, under that value. This holds for a literal, a name holding an atom
and any expression whose direct call is one value, `(at [5 6] 0)`,
`(reverse 5)`, `(if true 5 6)`, `(sum K)`, a helper's call or a value of
the rows' columns as a whole, `(if (> (count x) 5) 'a 'b)`, written bare or
as a by-dict value, beside other keys too
([#2149](https://github.com/RayforceDB/rayforce/issues/2149)):

```lisp
(select {s: (sum x) by: (at [5 6] 0) from: t})            ; key [5], s [45]
(select {s: (sum x) by: {k: 5} from: t})                   ; k [5], s [45]
(select {s: (sum x) by: {k: 5 g: g} from: t})              ; k [5 5 5], g [a b c], s [1 9 35]
(select {s: (sum x) by: {k: (> (count x) 5)} from: t})     ; k [true], s [45]
```

A keyless `prod` whose rows are all null is the empty product, `1` (`1.0`
for a float input), as the builtin `(prod [0Nl 0Nl])` is, with or without
`where:`. Under `by:` a group whose rows are all null keeps the null
(`0Nl`, `0Nf`) for `prod`, as for `min`, `max`, `first`, `last` and `avg`:

```lisp
(set t (table [k c] (list [0 0 1 1] [2 3 0Nl 0Nl])))
(select {p: (prod c) from: t where: (== k 1)})              ; p [1]
(select {p: (prod c) from: t by: k})                        ; k [0 1], p [6 0Nl]
```

**Migration for grouped `prod` ([#3194](https://github.com/RayforceDB/rayforce/issues/3194)).**
In a grouped `select`, the evaluator used to return `1` or `1.0` for some
nonempty all-null numeric operands. It now agrees with planned groups and
returns `0Nl` for I16, I32 and I64 or `0Nf` for F32 and F64. This affects
LIST, GUID and STR keys, composite keys containing a LIST, and ordinary
composite keys, for example beside `(reverse c)`. It can also affect an
ordinary single key without a sibling when the planner declines an
expression such as `(prod (fill c c))`.

The change applies inside expressions such as `(neg (prod c))`, including
calls in `do`, `if`, `list` and inlined helpers, and to products over
`reverse`, `asc` or `distinct`. To keep the identity explicitly, use
`(prod (fill 1 c))` for integers or `(prod (fill 1.0 c))` for floats.
Mixed groups still skip nulls and an empty operand still gives the identity.

### Aggregate sources

What an aggregate reads depends on what its argument is. A column, or an
expression over columns, gives one value per row, and each group aggregates
its own rows. A set verb over a column, `except`, `sect` or `union`, gives
no value per row; under `by:` it is applied to each group's rows, so
`(count (except s 'b))` counts each group's cells other than `b` and
`(sum (except v 10))` sums each group's values other than 10. A `list` or a
`type` of columns is each group's own value as well: `(count (list v))` is
`1` in every group and `(count (list v v))` is `2`, as outside a query,
also through a name bound to `list`. An `enlist` of a column is read as one
value a row, with and without `by:`, so `(count (enlist v))` is each
group's row count, also through a name bound to `enlist`: with `ge`
bound to it, `(count (ge v))` without `by:` had given `1`
([#2735](https://github.com/RayforceDB/rayforce/issues/2735)). `count` reads no value of its argument, but an error in
the argument is the query's, as it is for `sum`: with integers in `v`,
`(count (ss v))` and `(count (upper v))` under `by:` raise `type`, and over
five rows `(count (+ v [1 2]))` raises `length`. Until
2026-12 such a count, and one of a `list`, gave each group's row count
([#2250](https://github.com/RayforceDB/rayforce/issues/2250)).

A `scan`, `scan-left` or `scan-right`, with or without an initial value,
that an aggregate is taken of (`count`, `sum`, `first`, `last`, ...) in a
`select` without `by:` and with a callback written in place or one with an
effect, scans its collection once over the rows the query keeps when each
row's cell of the collection is an atom, which a scan refuses: a column
(not a LIST column), or atomic builtins over columns and atoms (`(* v 2)`,
`(neg v)`), or the builtins `reverse`, `asc` and `desc` and the elementwise
`not`, `signum`, `reciprocal`, `sin`, `cos`, `tan`, `asin`, `acos` and
`atan` over such. With `v` `[1 2 3 4]` and `w` `[40 10 30 20]`,
`(sum (scan (fn [a b] (+ a b)) (reverse v)))` under `where: (> w 20)`
reverses the kept `[1 3]` to `[3 1]`, scans it to `[3 4]` and gives `7`,
alone and beside `k: 7`, where alone it raised `type: scan: vec arg must
be a list` ([#3448](https://github.com/RayforceDB/rayforce/issues/3448));
`asc` gives `5`. A name of these held by a local or a global other than
the builtin keeps its earlier reading, and so does a collection that
calls one of them beside a vector as long as the table, written or named
(`(reverse (+ v [1 2 3 4]))`, `(+ (reverse v) [1 2 3 4])`): each row's
cell of it is a vector, scanned row by row as before. `iasc`, `idesc`, `distinct`, `rank`
and `raze` over a column are not read so: they still hand the scan each
row's value, and raise as before. A collection that reads no column (`(til 3)`, `[1 2 3]`,
`(list)`, a helper without an effect whose body is one such expression,
`(fn [] (til 4))`, or a global or local `w` that no column names, holding a
vector or a list) is scanned once too, even when `where:` keeps no row, as
`(count (til 4))` counts it. A name that is a column reads the column, also
when an output of the `select` has the name, unless that output is written
before the scan's: `(select {v: (count (scan C v)) from: t})` reads the
column `v`. A local of a column's name, or an earlier output's name, keeps
its earlier reading. With `v` `[1 2 3]`,
`(count (scan (fn [a b] (+ a b)) v))` is `3` alone, beside another
aggregate and beside `k: 7`, `2` under `where: (> v 1)`, and the callback
runs once per step, `(1,2)` then `(3,3)`; its first error is the query's.
Under `by:` each group is scanned as before. Without `by:` and without a
literal beside it, such a scan was handed each row's cell and raised
`type: scan: vec arg must be a list`, and a collection of no column was
scanned once per row, so `(count (scan (fn [a b] (+ a b)) [1 2 3 4]))` over
three rows, or the same over `w` set to `[1 2 3 4]`, was `3` with the
callback run nine times, and `0` when `where:` kept no row, now `4` with
three calls, as beside `k: 7`; `(count (scan C (list)))` was `3`, now `0`
([#3398](https://github.com/RayforceDB/rayforce/issues/3398)).

These keep the per-row reading they had, each row scanning its own copy:

- a scan that no aggregate is taken of, `(select {s: (scan C w) from: t})`,
  one list per row, the callback run once per step of each row;
- an initial value that reads a column over a collection of no column,
  `(count (scan C g w))`, `3` with twelve calls;
- a helper whose body is not one expression written in place, such as
  `(fn [] (do (til 4)))`, or one the query does not write in place (one
  with an effect): `(count (scan C (hd)))` is `3` with nine calls;
- a collection or an initial value that calls `enlist`, by its name, by a
  name holding it (`(set el enlist)`) or in a helper it calls
  (`(fn [] (enlist 1 2))`, `(fn [] (el 1 2))`): enlist stays the per-row
  constructor it is in a query, so `(count (scan C (enlist 1 2)))` and the
  same through either helper count the kept rows, `3` with three calls,
  `1` with one under `where: (> v 2)` and `0` with none when `where:`
  keeps no row.

A collection a row's cell may make a collection of, `(til v)`,
`(take w v)`, `(concat v v)`, `(list v g)`, or a helper's call over a
column beside a callback with an effect, is still built and scanned per
row when nothing but aggregates is beside it: `(count (scan C (concat v
v)))` is `3` with three calls, and `(count (scan C (concat v [4 5])))` is
`3` with six calls, `1` with two under `where: (> v 2)` and `0` with none
under `where: (> v 9)`. Beside `k: 7` the same is read once over the kept
rows, as before: `(til v)` raises `type`, `(concat v v)` is `6` with five
calls. Write the collection so each row's cell is an atom, or build it
outside the `select`, to get the same answer in both layouts.

Every aggregate of a scan read once applies to that one scan, not only
`count`. With `w` `[1 2 3 4]` and an effectful addition `C`,
`(first (scan C w))` is `1` and `(last (scan C w))` is `10`, an atom per
query, where each was the list `(list [1 3 6 10])`, the whole scan from one
row's run; the callback runs three times instead of nine. Only the shape and
the number of calls change for the scan itself: `(scan C w)` outside the
`select` is still `[1 3 6 10]` with three calls, so compute it there when
the whole vector is wanted. When `where:` keeps no row, these give `1`, `10`
and `4`, where they gave `0Nl`, `0Nl` and `0`; over an empty collection
(`[]`, `(til 0)`, `(list)`) the callback never runs, `first` and `last` are
`0Nl` and `count` is `0`, where each row used to get its own empty scan:
`(list [])`, and a count of the rows.

A vector as long as the table that such a scan's collection reads
elementwise, `[10 20 30]` in `(scan + (+ v [10 20 30]))` or a global `W`
holding it, is read at the rows `where:` keeps, as a column is and as
beside `k: 7`, and the scan runs once over them. With `v` `[1 2 3]`,
under `where: (> v 1)` the collection is `[22 33]`, its scan `[22 55]`, so
`first`, `last` and `sum` give `22`, `55` and `77`; under `where: (!= v 2)`
the scan is `[11 44]` and `sum` gives `55`; when `where:` keeps no row the
scan is empty: `sum` is `0`, `first` `0Nl`. Without `k: 7` this raised
`length`, `2` against `3`
([#3424](https://github.com/RayforceDB/rayforce/issues/3424)). A vector of
another length is read as written: `[10 20]` under `(> v 1)` gives `47`,
and `[10 20 30 40]` raises `length`, in both layouts. A collection reading
no column, such as `(+ [1 2 3] [10 20 30])`, is scanned whole as above.

The collection may itself be such a scan, `(scan F (scan G v))`, and so
may the initial value: the nest is read once over the kept rows, as beside
`k: 7`. With `v` `[1 2 3]`,
`(count (scan (fn [a b] (+ a b)) (scan (fn [a b] (+ a b)) v)))` is `3` alone
and beside `k: 7`, `2`, `1` and `0` under `where:` keeping two, one and no
row; with a named, an inline or an effectful callback in either place.
An effect runs once per step, the inner scan's steps first: `(1,2)`, `(3,3)`,
then `(1,3)`, `(4,6)`; under `where: (> v 1)` `(2,3)` then `(2,5)`; over one
kept row or none, no call. The inner callback's first error is the query's,
before any outer call; the outer callback's first error comes after the
inner scan completed, and no step runs after it. Without `by:` and without
a literal beside it, such a nest raised `type: scan: vec arg must be a
list`, as its inner scan was handed each row's cell
([#3417](https://github.com/RayforceDB/rayforce/issues/3417)). Each
callback, inner or outer, is one value handed to its scan: what its body
calls (`enlist` included) and the names of its parameters decide nothing;
the collections and initial values are what is looked at, so `enlist` or an
earlier output named there keeps the per-row reading.

A nest over a collection of no column is read once too, even when `where:`
keeps no row, as a single scan of it is. With `w` `[1 2 3 4]` and an
effectful addition `C`, over three rows: `(count (scan C (scan C w)))` was
`3` with the callbacks run eighteen times, now `4` with six;
`(first (scan C (scan C w)))` and `(last …)` were the list
`(list [1 4 10 20])`, or `0Nl` over no kept row, now `1` and `20`; and
`(count (scan C (scan C w) w))`, a nest as the initial value, was `3` with
21 calls, now `4` with seven: each as beside `k: 7`. For the old count use
`(count v)`; for the whole vector compute `(scan C (scan C w))`, which is
`[1 4 10 20]`, outside the `select`. A form written in several places of a
nest is looked at once in each role it has there: the same form as a
collection and as an initial value is looked at twice. A nest needing more
than 32 such looks (an effectful or inline callback; builtin and pure named
ones are read whole before this) keeps the per-row reading listed above, as
do an initial value reading a column over a collection of no column and
`enlist`. Only a nest an aggregate is taken of is read this way: one that
is an output on its own is not changed here, so over a collection computed
from a column, `(scan F (scan F (+ v 0)))`, it is still scanned per row and
raises `type`. Under `by:` each group is scanned as before.

A reduction over an inner reduction of `map` or `pmap` of one collection,
or of `scan`, `scan-left` or `scan-right` with or without an initial value,
whose callback is a lambda written in place and whose collection is a
column's name (not a `STR` or `LIST` column) is read once over the kept
rows, as with a named callback and beside `k: 7`. With `v` `[1 2 3]`,
`(sum (min (map (fn [x] (+ x 1)) v)))` is `6`, `(sum (min (scan (fn [a b]
(+ a b)) v)))` is `3`, and over a DATE column `d` of `[2024.01.01
2024.01.02]`, `(avg (min (map (fn [x] (+ x 1)) d)))` is `8767.0`. Over no
rows the answer is the named callback's: `[0]` for the `map` above. Without
`by:` and without a literal beside it, each row's cell, an atom, was handed
to the call, which raised `type: map: vec arg must be a list`
([#3569](https://github.com/RayforceDB/rayforce/issues/3569)). A callback
with an effect, `map` of several collections, and any other collection keep
the reading they had.

**Migration for `count (enlist v)` ([#3179](https://github.com/RayforceDB/rayforce/issues/3179)).**
Without `by:`, `(count (enlist v))` as a `select` output beside a scalar
or column, or as an `update` value, used to give `1`. It now counts kept
rows, just as it does alone, including through an alias of `enlist`.
With `v` = `[1 2 3 4]`, the count beside `k: 7` is `4`, `2` with
`where: (> v 2)`, and `0` with `where: (> v 4)`. An `update` writes the
count only to kept rows. For the former `1`, use `(count (list v))`.

In a keyless `select`, the same rule applies to a chain of single-argument
`enlist` calls on a column, including aliases and pure helpers that expand
to that chain ([#3399](https://github.com/RayforceDB/rayforce/issues/3399)).
With `v` = `[1 2 3]`, `(count (enlist (enlist v)))` beside `k: 7` used to
give `1`. It now gives `3`, just as it does alone or beside `m: (sum v)`,
and `0` when no rows pass the filter. Use `(count (list v))` to count one
outer item. A helper that wraps the count itself, such as
`((fn [a] (count (enlist (enlist a)))) v)`, still gives `1`. Alone or
beside another aggregate, such a chain is counted from the kept rows
without building a list for each row, as a single `enlist` is
([#3549](https://github.com/RayforceDB/rayforce/issues/3549)).

**Migration for computed and several-argument `enlist` counts ([#3558](https://github.com/RayforceDB/rayforce/issues/3558)).**
In a keyless `select`, the count of an `enlist` whose arguments read the
rows, computed or several, now counts the kept rows beside a literal too,
as it already did alone. With `v` = `[1 2 3 4]` and `w` = `[5 6 7 8]`,
beside `k: 7`, `(count (enlist (+ v 1)))` and
`(count (enlist (enlist (+ v 1))))` used to give `1`, and
`(count (enlist v w))` and `(count (enlist v 1))` used to give `2`; each
now gives `4`, `2` with `where: (> v 2)`, and `0` over no rows. A pure
helper written into the argument, such as `(P v)` with `P` =
`(fn [x] (+ x 1))`, counts the same way. The argument is still evaluated
once, so `(count (enlist (+ v [1 2])))` still raises `length`. These keep
their answers: an argument that reads no row or reads a column whole,
`(count (enlist (til 3)))` and `(count (enlist (at v 0)))` (`1`),
`(count (enlist (at v 0) w))` (`2`); one holding an aggregate,
`(count (enlist (enlist (sum v))))` and `(count (enlist (+ v (sum v))))`
(`1`); one calling a helper with an effect; and the count beside a column,
under `by:`, or in an `update`. For the former answer, count the list
whole: `(count (list (+ v 1)))` is `1` and `(count (list v w))` is `2`.

An argument that reads no column follows one of two rules, depending on
whether it is written as a value or computed.

A function is one value, not a scalar of the rows: with `gb` bound to `+`,
`(count gb)`, `(count +)` and `(count (fn [a] a))` are `1`, keyless and
under `by:`, in `select` and `update`, and `(sum gb)` or `(first (fn [a]
a))` is the function, as the direct call gives; a keyless select gives the
same over no rows, a `where:` keeping none or a table with none. An `if`
testing such a count takes the arm the direct call takes. An `update` whose
value is a function, such as `gb`, `(sum gb)` or `(fn [a] a)`, raises
`type`, new or existing column, under `where:` and over no rows too: a
function is no column value
([#2329](https://github.com/RayforceDB/rayforce/issues/2329)).

A keyless select of aggregates answers one row whatever rows it reads.
Over a table with no rows, with or without `where:`, and over a `where:`
that keeps no row, each aggregate gives its answer over no values:
`count` `0`, `sum` `0`, `prod` `1`, `all` `true`, `any` `false`, and the
null of its type for `min`, `max`, `avg`, `first`, `last`, `med` and the
deviations, the same row on a plain or a parted table (a parted table
whose partitions are all empty included). A select with `by:` over
no rows has no groups and gives no row, or the error the select gives over
rows (see [Queries over no rows](#queries-over-no-rows)):

```lisp
(set e (take (table [g v] (list [a b] [1 2])) 0))
(select {s: (sum v) n: (count v) m: (min v) from: e})   ; s [0], n [0], m [0Nl]
(select {s: (sum v) by: g from: e})                     ; no row
```

In a keyless select, `avg` and `med` of a single `first`, `last`, `min` or
`max` result give its numeric value when the inner reduction reads a DATE,
TIME or TIMESTAMP column. The column can be computed, as in
`(med (last (+ d 1)))`. The inner reduction skips nulls among the rows
kept by `where:`. Its result converts once to F64 in days
since 2000.01.01, milliseconds since midnight or nanoseconds since 2000.01.01,
respectively.
If no value remains, the aggregate is `0Nf`. As with other aggregates, a
sibling that produces rows repeats the result beside those rows.

```lisp
(set t (table [d] (list [2024.01.01 2024.01.02])))
(select {r: (avg (first d)) from: t})        ; r [8766.0]
(select {r: (med (first d)) n: 7 from: t})   ; r [8766.0], n [7]
(select {r: (avg (last d)) n: 7 from: t})    ; r [8767.0], n [7]
(select {r: (avg (first (+ d 1))) from: t})  ; r [8767.0]
(select {r: (avg (min d)) n: 7 from: t})     ; r [8766.0], n [7]
(select {r: (med (last (+ d 1))) n: 7 from: t}) ; r [8768.0], n [7]
```

In `(avg (first (if true (conv i) (h i))))`, the scalar condition selects
one column before `first` skips nulls. On nonempty input, `conv` runs once
on the selected rows and `h` never runs. With no rows, this conditional
skips both effectful helpers and gives `0Nf`. A selected pure expression
still reports errors. For example, with a DATE column `d`,
`(avg (first (if true (+ d d) (h d))))` raises a type error even on an
empty table, without calling `h`. The same holds for a named boolean or a
computed scalar test such as `(== 1 1)`. Wrapping the conditional in
arithmetic or an identity call preserves that error.

On nonempty input a scalar test such as `(> (max i) 0)` runs once over
the retained rows. Only the selected arm determines whether a standalone
aggregate needs to call a helper per row. For example, in
`(avg (first (if (== 1 1) (conv i) (pred i))))`, a row test inside
`pred` cannot make `conv` run more than once.

On empty input, do not rely on how often a helper runs. An identity
wrapper can change whether it runs at all. Move required side effects
outside the query.

The conversion uses the actual result, including
when a helper casts integers to TIMESTAMP or an inline function computes
the dates. For example, in `(avg (first ((fn [x] x) (conv i))))`, the
inline function receives the computed column once. This also applies
when calls are nested or a named helper wraps `(conv i)`. In a standalone
aggregate, a condition that depends on the current row still chooses
its arm per row, including when a helper receives the predicate as a
function argument or binds it with `let`. For example, when all three
rows satisfy a test, its selected helper runs three times. The rejected
helper never runs.

For a row-dependent helper, a standalone aggregate used to average or
take the median of the temporal cells and skip the inner reduction.
It now gives the same answer as projecting those cells into a column first.
For example, if `(if (> i 2) (inc1 d) d)` produces dates with day offsets
`[2 4 2 4]`, wrapping it in `avg` of `min` gives `2.0`, and `med` of `last`
gives `4.0`. Both previously gave `3.0`. This change applies only to
temporal cells. A literal sibling can still make the helper run once on
the column instead of once per selected row, except for the direct
`avg` of `first` conditional described below.

A standalone `avg` or `med` could previously run a scalar guard and the
selected helper per row, then reduce all those values. The helper's result
type is known only after it runs, so computing the column once also affects
numeric results. For example, if
`i` is `[1 2 3]` and `conv` adds one, the result is now `2.0` instead of
`3.0` for the literal `true` example above, even if the skipped helper
contains a row test. Use `(avg (conv i))` to average the full computed
column. Likewise, use `(med (conv i))` for its median. With the same inputs,
`(med (last (if true (conv i) (h i))))` gives `4.0`.

Previously, another output could make `avg` return the temporal value
or make `med` raise a type error. The conversion now rounds once to F64.
For a large TIMESTAMP, this can change the low bits of an average that
previously summed repeated copies of the value, even without a sibling.
Use the inner `first`, `last`, `min` or `max` directly to keep the temporal type
and exact nanoseconds. Remove any workaround for the former `med` error.
Calls on temporal atoms outside a query are unchanged.

In a keyless select, when the condition reads a row and the arms call
helpers with side effects, `(avg (first (if (> i 0) (h i) (f i))))` runs
only the selected helper for each row kept by `where:`, in order.
For numeric and
temporal results, `first` selects the first non-null cell before conversion
to F64. The first selected error stops the
query. For example, if the first row selects `(abs i i)`, its `arity`
error takes precedence over a helper that raises on a later row.

With no rows, a valid expression gives `0Nf` without calling predicate
helpers or evaluating either arm. Leading scalar guards and the first row
test still check arguments. For example, `(> (max i))` and `(check (> i))`
raise `arity`, and `(check unknownName)` raises `name` when `check` is a
helper and `unknownName` is undefined. Both `(check i i)` for a unary
helper and `(> (check i))` raise `arity` without calling `check`. The same
argument checks apply to helpers written inline.

An aggregate in a row test uses all the retained rows. For example, with
`where: (> i 1)`, both `[1 3 2]` and `[1 2 3]` give `(avg i)` of `2.5`.
The first retained row therefore takes the then arm of `(> i (avg i))`
for the first input and the else arm for the second.

For example, if `h` increments a counter and returns `(+ i 1)`, then
`i` of `[1 2 3]` gives `2.0` and three increments, even with `n: 7` before
or after the aggregate. With pure arithmetic arms `(+ i 1)` and `(+ i 10)`,
the conditional runs on columns and `first` takes the first non-null value, giving
`2.0` for the same rows. It also gives `2.0` if the unused arm calls a
helper that raises an error directly or through another helper. On empty
input that helper stays skipped. With `v` of `[0Nl 2 4]`, selecting `v` for
all three rows gives `2.0`. Selecting `(take i 2)` raises `length` because
two values cannot supply three rows.

A nested `if` chooses among rows that reach it. For example, on
`[1 2 3]`, `(if (> i 1) (if (> i 1) i (fail i)) (max i))` gives
`[3 2 3]` without calling the raising helper `fail`. The outer else
arm still sees all three rows, so replacing `(max i)` with `(take i 2)`
raises `length`. A named helper containing the inner test also skips rows
that did not reach it.

When a selected arm indexes, reshapes or reduces the retained column,
`first` takes the first non-null value of the combined result. For example,
on `[1 2 3]`, `(avg (first (if (> i 1) (h i) (sum i))))` gives `6.0`.
The first row selects the sum of all three values. The next two rows
still call `h` in order. Replacing the sum with `(take i 2)` raises
`length` before either call. With `(> i 0)`, the unused `take` has no
effect. The three calls to `h` give `[2 3 4]`, so `first` selects `2`
and `avg` gives `2.0`. Previously this gave `3.0`; omit `first` to
average all three values.

In this aggregate, a leading scalar test such as `(> (max i) 2)` runs
once over the retained column, whether or not a row test follows.
A helper that returns `(> (max x) 2)` for argument `x` also decides once
when called on `i`. A helper returning `(> x 1)` tests each row, whether
named or written inline.
A selected helper with no row test receives the column once. A nested
row test still makes its choice per row, including inside a selected
helper. For example, on `[1 2 3]`,
`(avg (first (if (> (max i) 2) (h i) (f i))))` gives `2.0` with one call
to `h` and no calls to `f`, alone or beside `n: 7`. Previously, the
standalone aggregate could test each row separately. To keep per-row
decisions, use a row test such as `(> i 2)` instead.

A preceding literal output such as `n: 7` supplies the same value to every row that
reads it. A preceding row output such as `m: i` supplies its value for the
current row. With both outputs, in either order, `(> m 1)` selects the
same rows as `(> i 1)` and a leading `(> n 1)` still decides once.

A keyless select gives every aggregate the argument `by:` gives its one
group, whichever route evaluates it: builtin calls over the columns, such as
`(first (at s (til 4)))`, `(sum (at c (til 4)))` or `(count (except s 'b))`,
and calls of a lambda the planner does not inline, which gets the column,
are evaluated over the whole column and their error is the query's (`(last (if c s d))` with SYM
and DATE arms raises `if: branches mix SYM and DATE`); over an empty
`where:` the answer is the null of the argument's type, `0Nd` for a DATE
lambda, `0x00` for U8, and `0Nl` for `first` or `last` of a LIST column, as
`(first (list))` is; and an answer that is a collection, such as the cell
of a LIST column, is one cell: `(first l)` over `(list (list 1) …)` is
`(list (list 1))`. `fold` and `at` of a column read the kept rows, as
[Running functions under `where:`](#running-functions-under-where) says:
`(sum (at c [3 2 1 0]))` is the sum of the kept rows at those indexes.

The same holds for an aggregate whose argument reads no column: an answer
that is a collection is one cell, and beside an output that reads the rows
every output row holds that whole cell, as a scalar answer is repeated.
With `v` `[1 2 3 4]`, `(first (list b))` beside `c: v` is a `LIST` column
holding `b` on each of the four rows, whatever `b`'s length, one or none
included (`[5]` gives the cell `[5]` on each row, not the value `5`),
whether `b` is a local, a global or a literal such as `[7 8 9]`, and
whether or not an earlier output has its name; under `where: (> v 1)` it
is on each of the three kept rows. `(last (list b))` and `(first gl)` of a global `LIST`
`gl` give one cell the same way, as does a `LIST`, a dict or a symbol
vector so picked. A later output that reads `q` reads that `LIST` column:
beside `q: (first (list b))`, `w: q` is the same cell on each row,
`w: (count q)` is the row count, `w: (+ q 1)` is a `LIST` of vectors and
`w: (sum q)` raises, as for any `LIST` column, whatever the local's name.
A string so picked is unchanged: it was already one string on every row
of a string column, and `w: (count q)` beside it is the string's length,
not the row count. The aggregate is evaluated once and its cell is shared
by the rows, not copied for each. A vector that is not such an aggregate is
still read as the rows: `q: b`, `q: [7 8 9]` and arithmetic
on the picked vector, `(+ (first (list b)) 1)`, give one element a row, and
raise `select: ragged columns` when their length is not the row count. An
`update` reads `(first (list b))` as a value for the rows, as before, so
one whose length is not the row count raises `length`
([#3173](https://github.com/RayforceDB/rayforce/issues/3173)).

**Migration for a collection picked by an aggregate such as `first` or `last` ([#3173](https://github.com/RayforceDB/rayforce/issues/3173)).**
Such an output used to be read as the rows on most routes: beside `c: v`
over four rows, `q: (first (list [7 8 9 10]))` gave the I64 column
`[7 8 9 10]`, and a vector or symbol vector of another length, a `LIST`
or a dict raised `select: ragged columns` or `select: output column
length … does not match`, also when a later output read `q`, unless a
local of the same name as an earlier output sent the select down another
route, which already gave the repeated cell. A vector or symbol vector of
one element was spread as its single value: `q: (first (list [5]))` gave
the I64 column `[5 5 5 5]` and a later `w: (+ q 1)` gave `[6 6 6 6]`; they
are now the `LIST` columns `[[5] [5] [5] [5]]` and `[[6] [6] [6] [6]]`, so
write `q: (first [5])` to keep the value. The four-row vector now gives the
`LIST` column holding `[7 8 9 10]` on every row; a later `w: (sum q)`, which
gave `[34 34 34 34]`, now raises, and `w: (+ q 1)` gives a `LIST` of
vectors instead of `[8 9 10 11]`. A query whose first error was there now
raises the next output's error, if any. A picked string is not affected.
To keep one element a row, write the vector itself, `q: b`, or bind it
before the select, `(let q4 (first (list b)))` and `q: q4`.

A nested reduction whose inner call is `first`, `last`, `min` or `max`
of a numeric row-dependent `if` reads the selected cells after `where:`,
as over the materialized column. The inner call gives one value, and the
outer `avg`, `med`, `min`, `max`, `sum`, `prod`, `count`, `dev` or `var`
reads that value repeated over the retained rows.
For example, with `i` equal to `[1 2 3 4]`, `X` equal to
`(if (> i 2) (inc1 i) i)` gives `[1 2 4 5]`. `(avg (min X))`,
`(avg (first X))` and `(med (min X))` give `1.0`. `(avg (max X))` and
`(med (last X))` give `5.0`. `(sum (min X))` gives `4` and
`(sum (max X))` gives `20`. Each result is the same with or without
`n: 7`. In each query a counted `inc1`
receives `3` then `4` separately. No call runs for a skipped arm or
a filtered-out row. If a helper changes a variable read by the
condition, the next row sees the new value. An error on an earlier
row stops later calls.

With only null cells, `avg` and `med` give `0Nf`. With no retained rows
they give `0Nf` without calling a helper, and the other reductions keep
their earlier result. An empty input still checks the first row
condition, so a missing name there raises an error.

A condition containing a whole-column verb such as `(> (reverse i) 2)`
keeps its column evaluation. With the same arms, the projected values
are `[2 3 3 4]` and the selected helper runs once on the column.

When a row first selects an aggregate inside an arm, the aggregate
reads the entire filtered column. A skipped aggregate never runs.
Replacing the fallback `i` with `(sum i)` gives `[10 10 4 5]`, so
`(avg (min X))` gives `4.0`. Replacing it with `(+ i 0)` leaves the
original values and call count unchanged. With `(at i 3)` as the
fallback, the index reads the fourth cell of the retained column,
giving `[4 4 4 5]`. A vector index must give one cell per retained row,
even when the index vector contains just one element.

If `try` catches an aggregate error, later rows see the same error
without calling the aggregate again. For example, in
`(if (> i 2) (try (sum (bad i)) 1) i)`, if `bad` raises on its first
call, the last two rows both get `1`.

After `where: (> i 1)`, the expression
`(if (< i 3) (inc1 i) (do (let a i) (sum a)))` gives `[3 9 9]`.
The first row calls `inc1` on `2`. The next row needs the sum, so
`a` binds to `[2 3 4]` and the last two rows share the result.
With `(+ (sum (whole a)) 1)` in place of `(sum a)` and `whole` adding
one to its input, the helper receives all three cells once. The result
is `[3 13 13]`, so `med` of `last` gives `13.0`.

A local can also supply both a column and a cell. On all four rows,
`(if (> i 2) (inc1 i) (do (let a i) (+ (sum a) (inc1 a))))`
gives `[12 13 4 5]`. The sum reads all four cells once, while each
call to `inc1` reads one cell. This also applies through a chain
of local names. For example,

```lisp
(if (< i 3) (inc1 i)
    (do (let a i) (let b a) (+ (sum b) (inc1 a))))
```

gives `[2 3 14 15]`. The first two calls to `inc1` happen before the
sum. With `(let a (+ i 1))` and `(inc1 i)` in the same expression,
the sum is `14` and the last cell is `19`. With `(let a (abs i))`,
`(sum (whole a))` calls `whole` once on `[1 2 3 4]`. If `whole`
returns its argument, the sum is `10` and the last cell is `15`.

Locals follow lexical scope. Each row that reaches a `let` runs it, in
order, even when nothing reads the name. In
`(if (> i 2) (inc1 i) (do (let a (raise "oops")) (sum i)))`, the first
row raises `"oops"` before `inc1` runs. A `let` whose name a reduction
reads, directly or through a later such `let`, is instead evaluated once
over the retained column, when a row first reaches it. Each row then
reads its own cell. In
`(if (< i 3) (inc1 i) (do (let a (whole i)) (+ (sum a) (inc1 i))))`,
`whole` receives `[1 2 3 4]` once, the column is `[2 3 14 15]`, and
`(med (last X))` gives `15.0`. An inner `let` of the same name shadows
the outer one for the rest of its `do`, so
`(do (let a i) (do (let a (+ i 1)) (+ (sum a) (inc1 i))))` sums `i + 1`
and ends in `19`.

Temporal results keep their existing dispatch, including when a helper
changes its cast target to `'DATE` before returning. Only a known
numeric result or an arm that raises can use the numeric row rules.
The query does not run a helper to discover its return type. A value
read from a global variable has no known type when the query has an
effect, because a helper may write the variable first. A helper that
sets `g` to a `DATE` and returns `g` keeps the existing dispatch,
whatever `g` held before the query.

A pure fallback that cannot fail, such as a numeric column, `+`, `-` or
`*` over such values, `abs`, `neg`, a numeric cast like `(as 'I64 i)`,
or `sum`, `min`, `max`, `first` or `last` of such a value, is evaluated
over the retained column at once. Only the selected helper calls run
per row.

Previously the standalone query applied the inner reduction to each
row's cell, so `(avg (min X))` and `(avg (max X))` both gave `3.0` and
`(sum (min X))` gave `12`.
Use `(avg X)`, `(med X)` or `(sum X)` to reduce all selected cells.
If you relied on a literal sibling to call
a helper once on a vector, move that call outside the query.

An `if` whose condition reads each row, with an arm that reads no row and
gives a `LIST`, holds that `LIST` whole in every row that takes the arm,
whatever its length. Such an arm is a global, a literal `(list …)`, a
builtin of those such as `(reverse L4)`, a `let` local bound to one, or an
`if` of one value that gives one. An aggregate of the `if` reads that
projected column, with or without `where:` and under `by:`. With `x`
`[1 2 3 4]`, `V` `[1 9 9 2]` and `L4` `(list 4 5 6 7)`, `(last (if (> x V)
L4 0))` and `(first (if (> (sum x) V) L4 0))` are both `(list (list 4 5 6
7))`, as `first` and `last` of `(if (> x V) L4 0)`, the column `(list 0 0 0
(list 4 5 6 7))`, give. A typed vector arm such as `[4 5 6 7]`, and an arm
that reads a column, such as a `LIST` column, still give each row its own
element ([#3266](https://github.com/RayforceDB/rayforce/issues/3266)).

Until 2026-12 such a `LIST` arm, when it was as long as the rows (or the
kept rows), gave each row one of its elements under an aggregate. The two
calls above gave `7` and `4`, `sum` of the `if` gave `7` where it now raises
`type`, and under `by:` a group took the elements at its rows' positions in
the table: `(if (> x V) L4 0)` by `k` `['a 'a 'b 'b]` gave group `b`
`[0 7]` and now gives `(list 0 (list 4 5 6 7))`. An `update` places the new
value as it places any aggregate's: a `LIST` as long as the rows is the
column. `(update {r: (last (if (> x V) L4 0)) from: t})` gave `r` `7` in
every row and now gives the cells `4 5 6 7`, as `(update {r: (last (list 1
L4)) from: t})` does. To keep the element per row, give the arm a typed
vector, `(raze L4)`, or make the list a column of the table and name it in
the arm: `(last (if (> x V) L 0))` over `(table [x L] (list [1 2 3 4] L4))`
is `[7]`.

In a keyless select, a directly nested aggregate that forms the whole
output can spread the inner atom over the kept rows
([#3179](https://github.com/RayforceDB/rayforce/issues/3179)).
When the inner call is a one-argument aggregate over a column or vector,
the outer `sum`, `prod`, `count`, `var`, `var_pop`, `stddev` or `dev` sees
one copy per kept row, even beside a scalar or a column. The exception
for `count` of a pure atom that reads no column (see below) takes priority:
with global `B` = `[7 8 9]`, `(count (sum B))` stays `1`, whereas
`(count (sum v))` counts the kept rows of column `v`. This spreading
rule applies to atoms. A vector cell is one value and is reduced whole,
whatever its length, alone, beside a scalar or beside a column
([#3531](https://github.com/RayforceDB/rayforce/issues/3531)). With
column `l` = `(list [1 2] [5 6] [100 200 300 400] [9 10 11 12])` and
`v` = `[1 2 3 4]`, `(sum (first l))` gives `3`. With `where: (> v 2)`
it gives `1000`, the sum of the first kept cell, even though that cell
has as many elements as the table has rows. `(count (first l))` gives
`4` and `(sum (+ (first l) 1))` gives `1004`. A reduction of the cell
inside arithmetic reads it whole too, written in place or through an
output that names it
([#3618](https://github.com/RayforceDB/rayforce/issues/3618)):
`(+ (count (first l)) 1)` gives `5`, `(+ (sum (first l)) (sum v))` gives
`1007`, and `{a: (first l) k: 7 r: (+ (count a) 1)}` gives `r` = `[5]`
(before, `3`, `707` and `[3]`). Beside `w: v`, each kept
row gets `1000`, and beside `b: (sum v)` the output is `a` = `[1000]`,
`b` = `[7]`. A one-element cell `[7]` gives `7`, not `28`, and a kept
cell of another length, such as `[100 200 300]`, gives `600`.
Until 2026-12, a cell as long as the table was read as a column and
filtered again by `where:`: these outputs gave `700`, `2` and `702`.
A cell of another length raised `length` when the output stood alone
or beside an aggregate of a column (beside a scalar it was already
reduced whole), and `[7]` gave `28` alone and `14` beside `(sum v)`.

With `v` = `[1 2 3 4]` and a separate vector `B` = `[7 8 9]`,
`(sum (sum v))`, `(sum (count v))` and `(sum (count B))` give `40`, `16`
and `12`. With `where: (> v 2)` they give `14`, `4` and `6`. Beside
`k: 7` the result has one row, with all three sums zero if no rows pass.
Beside `w: v` each kept row gets the same answers. Over all four rows,
`(count (sum v))` gives `4` and `(prod (count v))` gives `256`.
For the previous mixed projection values (`10`, `4`, `3`, `1` and `4`),
write `(sum v)`, `(count v)`, `(count B)`, `(count 7)` and `(count v)`, respectively.

The outer `count` also spreads nonnumeric atoms. For a symbol, date or
GUID column `s`, `(count (first s))` beside `k: 7` now gives `4` on four
rows and `0` on an empty table or empty filter, instead of `1` in each
case. Use `(count 7)` for a single value of `1`.

To reduce the inner value only once, you can also select it alone and
apply the outer function to the resulting one-element column.

Arithmetic **between** the two reductions spreads the same way
([#3325](https://github.com/RayforceDB/rayforce/issues/3325)). The inner
expression can combine direct aggregates and numeric literals with
`+`, `-`, `*` and `/`. The outer reduction sees a scalar result once per
kept row.

For an outer `sum`, the full set is `+`, `-`, `*`, `/`, `%`, `div`, `pow`,
`neg` and `abs`, as for `count` and `prod`. A global, parameter or `let`
bound to a numeric scalar works like a literal. A local `c` hides a
column named `c`, and the column takes precedence over a global `c`.
A vector returned by an inner reduction keeps its length, even when
it has one element. For example, beside `k: 7` or `w: v` with
`v` = `[1 2 3 4]`, `(sum (neg (+ (first (enlist [2])) (sum v))))`
gives `-12` per output row. Here `first` returns the vector `[2]` as
one cell, so the row-wise constructor rule below does not apply.
Computing the same vector with `(abs [-2])` also gives `-12` beside
either sibling. In contrast, `(sum [1 1])` produces the atom `2`.
Using that expression in place of `[2]` gives `-18` because each row
contributes `(neg (+ 2 v))`.
A free singleton vector is a separate case. With
`B` = `[1]`, `(sum (+ B (sum v)))` over `[1 2 3 4]` still gives `44`
alone and `11` beside `k: 7`.

A nested reduction, an aggregate with another aggregate in its argument,
is one value even when it reads no column, as over a literal or a global
vector. Beside outputs that are literals, such as `k: 7`, the select has
one row ([#3562](https://github.com/RayforceDB/rayforce/issues/3562)).
With `B` = `[1]` over `v` = `[1 2 3 4]`, `(sum (sum B))`,
`(sum (+ 0 (sum B)))`, `(sum (sum [1]))` and `(sum (first B))` give `[4]`
beside `[7]`, `[3]` under `where: (> v 1)` and `[0]` when no row is kept,
as they do alone; `(max (sum B))` gives `[1]` and `(med (sum B))` `[1.0]`.
The same nested reduction in the body of a lambda written in place is one
row alone as well: `((fn [] (sum (sum [1]))))` gives `[1]`. An aggregate
of one constant with no aggregate inside, such as `(count c)` in a helper
or `(sum (as 'F64 a))` after `a: 7`, keeps its rows, and so does a select
of literals alone, `{k: 7 from: t}`.

**BREAKING CHANGE (#3562).** Beside a literal output, these nested
reductions gave one row per kept row, the value repeated, and no row when
none was kept: `(sum (sum B)) k: 7` gave `[4 4 4 4]` beside `[7 7 7 7]`,
and `(sum (neg (sum 1))) k: 7` gave `[-4 -4 -4 -4]`. Alone, the same nested
reduction in a lambda written in place, `{r: ((fn [] (sum (sum [1])))) from: t}`,
gave `[1 1 1 1]` and gives `[1]`. To repeat the value on every row, take
from the result, as `(take (at R 'r) (count t))` with `R` the select's
table and no `where:`.

**BREAKING CHANGE (#3351).** With `v` = `[1 2 3 4]` and `c` = `0`,
adding `k: 7` or `w: v` now preserves the standalone sums below.
With `where: (> v 2)`, only two rows contribute. Where the inner
reduction reads a column, as below, drop the outer `sum` to keep the
previous single contribution beside a literal.

| Expression | All rows | Filtered | For the previous result |
|---|---:|---:|---|
| `(sum (+ c (sum v)))` | 40 | 14 | `(+ c (sum v))` |
| `(sum (div (sum v) 3))` | 12 | 4 | `(div (sum v) 3)` |
| `(sum (% (sum v) 3))` | 4 | 2 | `(% (sum v) 3)` |
| `(sum (pow (sum v) 2))` | 400.0 | 98.0 | `(pow (sum v) 2)` |
| `(sum (neg (sum v)))` | -40 | -14 | `(neg (sum v))` |
| `(sum (abs (sum v)))` | 40 | 14 | `(abs (sum v))` |

The same operators follow the row-wise `enlist` rule below. For example,
`(sum (div (sum (first (enlist v))) 3))` adds `0 + 0 + 1 + 1` and gives
`2` even beside `k: 7`. For the previous `3`, write `(div (sum v) 3)`.

Dropping the outer `sum` is not enough when the inner reduction is over
a literal. Beside `k: 7`, `(sum (neg (sum 1)))` gave `[-1 -1 -1 -1]`
before #3351 and gives the one row `[-4]` now (it gave `[-4 -4 -4 -4]`
until [#3562](https://github.com/RayforceDB/rayforce/issues/3562)).
Write `(neg 1)` for the `[-1 -1 -1 -1]` of before #3351; `(neg (sum 1))`
gives `[-4]`, not `-1`. Similarly,
`(sum (neg (+ (sum v) (sum 1))))` previously gave `[-11]`. Write
`(neg (+ (sum v) 1))` to keep `[-11]`, since
`(neg (+ (sum v) (sum 1)))` gives `[-14]`.

A cell whose shape is known only when it runs, such as an `at` or an
`if` with a row test, stays with the row evaluator in every layout. For
example, `(sum (neg (+ (first (enlist (if true 2 3))) (sum v))))` gives
`-18` alone and beside `k: 7`. An `if` with a row test only takes each
row's arm, so an arm no row takes never fails. When both arms have the
same numeric type, the rows are still picked without one call per row,
also for computed arms such as `(floor v)`. A test that reads no column
runs only the arm it picks, once for all rows. Its vector arms stay one
cell: `(sum (neg (+ (first (enlist (if true [2] [3]))) (sum v))))`
still gives `-12` beside `k: 7`.

Any other call is a row's cell. That covers every call except a
literal, atomic arithmetic on one, a numeric cast and an `if` with a
constant test: for example `at`, `reverse`, `til`, `asc`, `distinct`,
`concat`, `first` of a list or a dictionary lookup. When such a cell is
a vector, `first` or `last` of its `enlist` passes that vector to the
outer `sum`. That now raises `type` beside `k: 7` or `w: v`, as it already
did alone. Before, `(sum (neg (+ (first (enlist (reverse [2]))) (sum v))))`
gave `-12`, `(til 1)` in place of `(reverse [2])` gave `-10` and
`(at (list [2 5] [3]) 0)` gave `-27`. To keep those results, drop `first`
and `enlist` and keep the outer `sum`:
`(sum (neg (+ (reverse [2]) (sum v))))` gives `-12` beside either
sibling, and alone too. Where the call reads its own vector literal row
by row, as `(distinct [2 2])` does there, bind its value to a name
first: with `d` = `(distinct [2 2])`, `(sum (neg (+ d (sum v))))` gives
`-12`.

A pure helper written in place reads as its expansion here too. With
`N` = `(fn [x] (neg x))` and `H` = `(fn [x] (+ 0 x))`,
`(sum (N (+ (first (enlist (reverse [2]))) (sum v))))` and
`(sum (H (+ (first (enlist (reverse [2]))) (sum v))))` raise `type`
beside `k: 7` or `w: v` as alone, where they gave `-12` and `12`. With
`Dv` = `(fn [x] (div x 3))`, `(sum (Dv (sum (first (enlist v)))))`
gives `2` beside `k: 7`, as alone, not `3`. To keep the previous
results, call the helper outside the outer `sum`, as in
`(N (+ (reverse [2]) (sum v)))` or `(Dv (sum v))`.

A weighted sum takes the same operators: `(sum (neg (wsum v v)))` gives
`-120.0` and `(sum (div (wsum v v) 2))` gives `60.0` beside `k: 7` or
`w: v`, as alone, where they gave `-30.0` and `15.0`. Drop the outer `sum`,
as in `(neg (wsum v v))`, to keep the single contribution.

A computed vector stays one cell even when it is as long as the table.
Beside `k: 7`, `(sum (neg (+ (first (enlist (abs [-2 -3 -4 -5]))) (sum v))))`
gives `-54`, and `-23` with `where: (> v 2)`. Beside `w: v` each kept row
shows that total.

Beside a literal or column, the operands are still checked from left to
right, even when no rows are kept. With a symbol column `s`,
`(sum (div (avg s) (sum (enlist unknown))))` raises `type` from `avg`
before the name `unknown` is looked up. A row-tested `if` on the right,
as in `(first (enlist (if (> v 0) unknown 1)))`, does not hide that error.

For example, over `v` = `[1 2 3 4]`, `(sum (+ 0 (sum v)))` gives
`40` and `(sum (* 2 (sum v)))` gives `80`, alone or beside `k: 7`.
With `where: (> v 2)` they give `14` and `28`. Both sums give `0` when
no rows pass. Beside a column like `w: v`, each kept row gets the same
answer and an empty selection has no output rows. A row-dependent
operand still reads each row's value. For example, `(sum (+ (sum v) v))`
adds `10` to each of the four values and gives `50`.

**BREAKING CHANGE (#3325).** Beside a literal like `k: 7` or a column like
`w: v`, these sums previously gave `10` and `20`. Beside another aggregate
like `s: (sum v)`, they already gave `40` and `80`.
To keep `10` and `20`, drop the outer sum and write `(+ 0 (sum v))` or
`(* 2 (sum v))`.

The row count applies only once. In `(sum (+ (sum v) (sum 1)))`, the
inner `(sum 1)` contributes `1`, so the outer sum gives `44` even beside
`w: v`. The same holds for `(sum [1])` in place of `(sum 1)`.
For the previous result of `11` beside `k: 7`, write `(+ (sum v) 1)`.
For the previous `14` beside `w: v`, write `(+ (sum v) (count v))`.

Arithmetic **outside** the outer reduction turns off this spreading.
With `v` = `[1 2 3 4]`, `(+ 0 (sum (+ (sum v) (sum 1))))` gives `14`
because `(sum 1)` counts all four rows. Replacing `(sum 1)` with
`(sum (first v))` gives `11` because the first value contributes once.
Without the outer `(+ 0 ...)`, both sums give `44`. These answers hold
alone and beside `k: 7`. Helpers that the planner does not inline are
an exception. In the examples below for
[#3323](https://github.com/RayforceDB/rayforce/issues/3323),
[#3348](https://github.com/RayforceDB/rayforce/issues/3348) and
[#3375](https://github.com/RayforceDB/rayforce/issues/3375), the final
atom still spreads under outer arithmetic.

**Weighted sums ([#3413](https://github.com/RayforceDB/rayforce/issues/3413)).**
With `v` = `[1 2 3 4]` and `w` = `[10 20 30 40]`, the builtin
`(wsum w v)` gives `300.0`. In a keyless select, `(sum (+ 0 (wsum w v)))`
and `(sum (H (wsum w v)))` with `(set H (fn [x] (+ 0 x)))` both give
`1200.0`. With `where: (> v 2)`, two rows remain and the total is
`2 * 250.0 = 500.0`. Adding one instead of zero gives `1204.0` and
`502.0`. With no kept rows the outer sum gives `0.0` even when adding
one. Beside `c: v` each kept row gets the total, so an empty selection
returns no rows. Both nested forms still raise `domain` with `by:`.

**BREAKING CHANGE (#3413).** A keyless `sum` now counts scalar arithmetic
(`+`, `-`, `*` or `/`) on `wsum` once per kept row, directly or through a
pure arithmetic helper. This includes literal vectors, a second `wsum`
and column aggregates. For example, `(sum (+ 0 (wsum [2] [3])))`
beside `c: v` gives `24.0` on each of four rows. The pair contributes
`6.0` once before the outer sum counts the rows.

Previously, adding a literal (`k: 7`), a computed
scalar (`s: (+ 1 (sum v))`) or a projected column (`c: v`) could change
the first example from `1200.0` to `300.0`.

For the single weighted value, select `(+ 0 (wsum w v))` or
`(H (wsum w v))` directly. Similarly, `(* 2 (wsum w v))` gives `600.0`
instead of `2400.0`, and `(+ (wsum w v) (sum v))` gives `310.0` instead
of `1240.0`. Select `(+ 1 (wsum w v))` to keep `1.0` beside `k: 7` when
no rows pass.

**When another reduction acts on a constant**, dropping the outer
`sum` can change that reduction's contribution. For example, in
`(sum (+ (wsum w v) (sum 2)))` beside `k: 7`, the old result was `302.0`.
Dropping the outer `sum` gives `300.0`, or `308.0` with `(sum [2])` and
`316.0` with `(prod 2)`.

For direct addition, choose the replacement by layout. Each pair of
values below shows all four rows followed by `where: (> v 2)`. Beside
`c: v`, each kept row gets the indicated value.

| Second operand of `+` | New outer sum | Keep the old result beside `k: 7` | Keep the old result beside `c: v` |
|---|---|---|---|
| `(sum 1)` or `(sum [1])` | 1204 / 502 | `(+ 1 (wsum w v))` (301 / 251) | `(+ (wsum w v) (count v))` (304 / 252) |
| `(sum 2)` or `(sum [2])` | 1208 / 504 | `(+ 2 (wsum w v))` (302 / 252) | `(+ (wsum w v) (* 2 (count v)))` (308 / 254) |
| `(prod 2)` | 1208 / 504 | `(+ 2 (wsum w v))` (302 / 252) | `(+ (wsum w v) (pow 2 (count v)))` (316 / 254) |

With `(set A (fn [x y] (+ x y)))`, `(sum (A (wsum w v) (sum 1)))`
also gives `1204.0` or `502.0`. The helper previously added one even
beside `c: v`. Select `(A (wsum w v) (sum 1))` directly to keep `301.0`
or `251.0` per row.

The rule for a reduction **inside** a helper stays the same. With
`(set F (fn [x] (+ x (sum 1))))`, `(sum (F (wsum w v)))` beside `k: 7`
still gives `301.0`, or `1.0` with no kept rows.

With an empty filter result or table, the nested sums in the table give `0.0` beside
`k: 7`, while the replacements there give the constant offset (`1.0` or
`2.0`). Beside `c: v`, all these queries return no rows.

**An enlist beside `wsum` ([#3538](https://github.com/RayforceDB/rayforce/issues/3538)).**
A reduction of an `enlist` that reads no column, such as
`(sum (enlist 1))`, is a constant next to `wsum`, like `(sum [1])`. So
`(sum (+ (wsum w v) (sum (enlist 1))))` gives `1204.0` alone, beside
`s: (sum v)` or `k: 7`, and on each row beside `c: v`. With
`where: (> v 2)` it gives `502.0`. With no kept rows or an empty table it
gives `0.0`, and beside `c: v` it returns no rows. The same holds through
a pure helper, as in `(sum (H (+ (wsum w v) (sum (enlist 1)))))` or
`(sum (+ (H (wsum w v)) (sum (enlist 1))))`. Previously, alone or beside
`s: (sum v)` it raised `type` (`wsum expects two numeric vectors, got
i64 and i64`), and beside `k: 7` or `c: v` it gave `301.0` (`251.0` with
`where: (> v 2)`, `1.0` beside `k: 7` with no kept rows).

**BREAKING CHANGE (#3538).** To keep `301.0`, `251.0` and `1.0`, select
`(+ 1 (wsum w v))` directly. It gives the same values beside `k: 7`, and
`301.0` or `251.0` on each row beside `c: v`. An `enlist` that reads a
column, such as `(sum (enlist v))`, keeps its previous plan beside
`wsum`, and so does the form without `wsum`: `(sum (+ c (+ (sum v) (sum (enlist 1)))))` with
`(set c 0)` stays `14`.

**A helper reading a numeric global
([#3419](https://github.com/RayforceDB/rayforce/issues/3419)).** With
`(set z 0)` and `(set L (fn [x] (+ z x)))`, the planner inlines `L` with
the global's current value, so `(sum (L (wsum w v)))` reads as
`(sum (+ 0 (wsum w v)))`: `1200.0` alone, beside `k: 7` or `s: (sum v)`
and on each row beside `c: v`, and `500.0` with `where: (> v 2)`. `wsum`
takes the kept vectors once. Previously, alone it raised `type` (`wsum
expects two numeric vectors, got i64 and i64`) and beside `k: 7` it gave
`300.0`. With `(set z 1)` it gives `1204.0` and `502.0`, as
`(+ 1 (wsum w v))` does; with no kept rows it gives `0.0`. The same holds
when `quote` is rebound, and for an inner `sum`: `(sum (L (sum v)))` gives
`40` beside `k: 7` (was `10`), as `(sum (H (sum v)))` does (#3403).
The global is the helper's: a caller's local `z` does not change it, a
column `z` of the table is read per row (`1210.0`, `507.0`), and a helper
closing over a `let` local is not inlined and keeps its one value
(`300.0`, `250.0`). Select `(L (wsum w v))` directly for the single value.

A keyless `sum` refuses an absolute time in its argument the same way in
every layout ([#3331](https://github.com/RayforceDB/rayforce/issues/3331)).
With a DATE column `d`, `(sum (+ 0 (first d)))` raises `type` (`sum
expects a numeric or time-duration vector, got DATE`) alone, beside
`k: 7` and beside `w: d`, with one kept row, with no kept rows and on an
empty table. A helper that returns the date, as in `(sum (H (first d)))`
with `(set H (fn [x] (+ 0 x)))`, raises the same error. `(sum (first d))`
raises `type` too, with `select: aggregation does not admit input type
DATE`. Arithmetic that gives a TIMESTAMP is refused the same way. A TIME
or TIMESPAN result is still a duration: with a TIMESPAN column `s`,
`(sum (+ 0 (first s)))` is twice the first span over two rows in every
layout. An error in an earlier output or in the argument wins, and a
later output cannot replace this one. This covers the argument of the
`sum` only: arithmetic outside it, as in `(+ 1 (sum (H (first d))))`,
follows its own rules.

**BREAKING CHANGE (#3331).** Beside a literal like `k: 7` or a column like
`w: d`, these sums previously returned the first date or timestamp
unchanged. For that value, drop the outer sum and write `(first d)`,
`(+ 0 (first d))` or `(H (first d))`.

A keyless aggregate of one value of a type it does not admit raises the
same error in every layout
([#3553](https://github.com/RayforceDB/rayforce/issues/3553)). With a
SYM column `y`, `(sum (first y))` raises `type` (`select: aggregation
does not admit input type SYM`) alone, beside `k: 7` and beside `w: v`,
with the sibling first or last, with one kept row, with no kept rows and
on an empty table. The same holds for a GUID or STR column. It also holds
for `last`, `max` or `min` in place of `first`, and for `prod`, `avg`,
`med`, `var` and `dev` in place of `sum`. `prod` also refuses a DATE,
TIME, TIMESTAMP or TIMESPAN this way. Admitted values keep their answers:
`(max (first y))` beside `k: 7` gives `a`.

**BREAKING CHANGE (#3553).** Beside a literal like `k: 7` or a column like
`w: v`, these outputs previously returned the symbol, GUID, string or
time unchanged, or `0Nf` for `avg` over no rows. For that value, drop the
outer aggregate and write `(first y)`.

A boolean or duration literal between the reductions spreads like a
number ([#3420](https://github.com/RayforceDB/rayforce/issues/3420)).
Direct arithmetic promotes a boolean to `I64` and keeps a TIME or
TIMESPAN a duration, and the outer `sum` adds that result once per kept
row, alone and beside a literal or column. Over `v` = `[1 2 3 4]`:

| Expression | All rows | `where: (> v 2)` | No rows |
|---|---:|---:|---:|
| `(sum (+ true (sum v)))` | 44 | 16 | 0 |
| `(sum (* true (sum v)))` | 40 | 14 | 0 |
| `(sum (+ 10:00:00.000 (sum v)))` | 40:00:00.040 | 20:00:00.014 | 00:00:00.000 |
| `(sum (+ 1D00:00:00.000000000 (sum v)))` | 4D00:00:00.000000040 | 2D00:00:00.000000014 | 0D00:00:00.000000000 |

Operand order does not matter, and beside `w: v` each kept row shows the
total. A null duration is skipped as alone: `(sum (+ 0Nt (sum v)))` gives
`00:00:00.000`. A TIME sum wraps at its 32-bit range the same way in every
layout. A DATE or TIMESTAMP literal is still refused as above. A name
bound to a boolean or duration is not covered by this rule yet.

**BREAKING CHANGE (#3420).** Beside a literal like `k: 7` or a column like
`w: v`, these sums previously counted the literal arithmetic once:
`11`, `10`, `10:00:00.010` and `1D00:00:00.000000010` above, and the
literal alone (`1`, `10:00:00.000`) when no rows were kept. To keep the
single value, drop the outer sum: `(+ true (sum v))`,
`(+ 10:00:00.000 (sum v))` or `(+ 1D00:00:00.000000000 (sum v))`.

When the arithmetic under an outer `sum` contains an `enlist` constructor
and reads a column, the **whole expression** runs on each kept row, as it
does when the `sum` is the only output.
For example, `(sum (+ 0 (sum (first (enlist v)))))` sums `v` once.
In `(sum (+ (sum v) (sum (enlist 1))))`, each row contributes its
value of `v` plus one. A null plus one is null, so the outer sum skips
that row. With `v` = `[0Nl 0Nl 0Nl 4]` the result is `5`. With
`[1 2 3 4]` it is `14`, or `9` with `where: (> v 2)`. Beside a literal
or column the latter two results were previously `11` and `8`.
To add one just once, write `(+ (sum v) 1)`.

A free vector as long as the table counts as a column here, one value
per row. With `B` = `[1 2 3 4]`, `(sum (+ (sum (enlist 1)) (sum B)))`
gives `14`, or `9` with `where: (> v 2)`, in every layout. Beside a
literal or column it previously gave `11` and `8`; for those, write
`(+ (sum B) 1)`. A free vector of any other length is one value for every
row. With `[7 8 9]` in place of `B`, the result is `25` per kept row.

Beside a literal or column, these operands are checked from left to
right, for any column type, even on an empty table or when `where:`
keeps no rows. Each operand that reads no column is evaluated once.
With `where: (> v 9)` on the four integers above,
`(sum (+ (sum v) (sum (enlist 'x))))` raises `type`. Replacing `'x`
with an undefined name raises `name`. If `v` itself is a SYM column,
its sum raises `type` before the undefined name is reached. Valid inputs
still sum to `0` when no rows are kept.

When the `sum` is the only output, or sits only beside other aggregates,
the same checks apply as long as every part that reads a column is a
numeric column, combined only by `+ - * /`, `sum`, `count`, and `first`
or `last` of an `enlist`. That covers both examples above. Any other
part, such as a SYM or DATE column, an `if`, or another function of a
column, keeps the row-by-row evaluation. Its errors then appear in row
order, as before, and an empty selection still gives `0`. The SYM
example above still raises `name` there, as before. For example,
`(sum (+ (count (sum s)) (sum (enlist 1))))` over a four-row SYM column
`s` gives `8` alone, as before.

**Migration for lone and aggregate-only sums (#3350).** These queries
over numeric columns could previously return `0` on an empty selection
or report a later error first. Bind missing names and supply numeric
values to `sum`. If the operands should only run when rows remain, check
the filtered row count first. Then use `if` to return `0` without
running the select when that count is zero.

An explicit singleton vector such as the result of `(first (enlist [2]))`
stays a vector, so `(sum (+ 0 (first (enlist [2]))))` gives `2`.
This does not generalize to a singleton cell read from a LIST column.
With `l` = `(list [2] [3 4] [4] [5])`, `(sum (+ 0 (first l)))` currently
gives `8` alone and `2` beside `k: 7`.

For outer `count` and `prod`, arithmetic **inside** the reduction also
spreads an atom when it combines inner reductions
([#3337](https://github.com/RayforceDB/rayforce/issues/3337)).
With the same four rows, `(+ (sum v) (sum (enlist 1)))` gives `11` once.
As the argument of `count` it counts four times, and as the argument of
`prod` it gives `11 × 11 × 11 × 11 = 14641`. With `where: (> v 2)` the
answers are `2` and `64`. With no kept rows they are `0` and `1`.
Beside `w: v` the answer appears on each kept row. A vector keeps its own
length. For example, `(+ (sum v) (enlist 1 2 3))` gives `[11 12 13]`
over all four rows, so its count is `3` and its product is `1716`.

For the old answers beside a literal, use `(count 7)` for a constant
`1` and select `(+ (sum v) (sum (enlist 1)))` directly for `11` (filtered
to two rows, `8`). For the old standalone products `120` and `20`, use
`(prod (+ v 1))` to add one to each kept cell before multiplying.

The same applies when the inner reduction is the **argument** of a
helper the planner writes in place, when what it writes is the
arithmetic above: a named or literal `fn` whose body is one expression
of arithmetic over its arguments, with no side effects and no aggregate
([#3341](https://github.com/RayforceDB/rayforce/issues/3341)). Only
the argument decides. With `(set h (fn [x] (+ x 1)))`,
`(prod (h (sum v)))` and `(prod ((fn [x] (+ x 1)) (sum v)))` read as
`(prod (+ (sum v) 1))`. Each gives `14641` alone, beside `k: 7` or
another aggregate, and on each kept row beside `w: v`. With
`where: (> v 2)` it gives `64`. With no kept rows, or on an empty table,
it gives `1`, even for a helper that adds `2`. `count` gives `4`, `2` and
`0`. Previously, beside a literal, the product was `11` (`8` when
filtered, `2` on an empty table with the `+ 2` helper) and the count was
`1`. For the old value, select `(h (sum v))` directly. A helper whose body
calls an aggregate keeps its one value (see below). A helper the
planner leaves as a call, such as one with an effect, runs once on the
inner aggregate and its atom stands for every kept row (see
[#3348](https://github.com/RayforceDB/rayforce/issues/3348) below); under
`by:` the nested product is still refused with `domain`.

Only such arithmetic spreads. A pure body of several statements, a
`let` or an `if`, such as `(fn [x] (let y (+ x 1)) y)` or
`(fn [x] (if (> x 5) (+ x 1) 0))`, is not followed: its product gives
`14641` alone but still `11` beside `k: 7`, as a direct `let` or `if`
around `(sum v)` does. Write the arithmetic as one expression, or
`(prod (+ (sum v) 1))` directly, for the spread value.

An outer `sum` follows the same #3341 argument rule
([#3403](https://github.com/RayforceDB/rayforce/issues/3403)). Such a
helper call reads as the arithmetic it writes between reductions (see
[#3325](https://github.com/RayforceDB/rayforce/issues/3325) above). With
`(set H (fn [x] (+ 0 x)))`, `(sum (H (sum v)))` and
`(sum ((fn [x] (+ 0 x)) (sum v)))` read as `(sum (+ 0 (sum v)))`. Each
gives `40` alone, beside `s: (sum v)` or `k: 7`, and on each kept row
beside `w: v`. With `where: (> v 2)` it gives `14`. With no kept rows, or
on an empty table, it gives `0`, even for a helper that adds `2`. On a
two-row TIMESPAN column `s` = `1000` and `2000` nanoseconds,
`(sum (H (first s)))` gives `2000` ns and `(sum (H (sum s)))` gives
`6000` ns, alone and beside `k: 7`. A helper whose body calls an
aggregate, such as `(sum (+ 0 (g v)))` with `(set g (fn [x] (sum x)))`,
keeps its one value `10` (#3377). Only the helper's arithmetic spreads:
an identity helper `(fn [x] x)` writes none, so `(sum (I (sum v)))` still
gives `10` beside `k: 7`.

The helper may sit anywhere under the outer sum: the whole argument reads
as its expansion. `(sum (+ 1 (H (sum v))))` is `(sum (+ 1 (+ 0 (sum v))))`
and gives `44`; `(sum (+ (sum v) (I 1)))` is `(sum (+ (sum v) 1))` and
gives `44`; `(sum (H (I (sum v))))` and `(sum (I (+ 0 (sum v))))` are
`(sum (+ 0 (sum v)))` and give `40`; `(sum (H (sum [1 2])))` gives `12`
and `(sum (H (sum (enlist 1))))` gives `4`. Each gives that value alone,
beside `k: 7` and on each row beside `w: v`. An `enlist` of a column under
a helper keeps its one value. Weighted reductions of two arguments such
as `wsum` are not covered here. A helper the planner leaves as a call,
such as one with an effect, still runs once per query. A `let` body still
gives `10` beside `k: 7`. Under `by:`, the nested sum is still refused
with `domain`.

It takes the direct sum's route, so beside a literal or a column it costs
what `(sum (+ 0 (sum v)))` costs, whatever the table's width.

**BREAKING CHANGE (#3403).** Beside a literal like `k: 7` or a column like
`w: v`, `(sum (H (sum v)))` gave `10`, or `7` with `where: (> v 2)`. With
the `+ 2` helper and no kept rows, it gave `2`. The same holds for an
arithmetic helper around any other reduction (`first`, `avg`, `count`,
`max`, …) and wherever the helper sits under the outer sum: it now counts
once per kept row there too. On the two-row TIMESPAN column,
`(sum (H (first s)))` gave `1000` ns beside `k: 7` and now gives `2000` ns.
`(sum (+ 1 (H (sum v))))` and `(sum (+ (sum v) (I 1)))` gave `11`,
`(sum (H (I (sum v))))` and `(sum (I (+ 0 (sum v))))` gave `10`,
`(sum (H (sum [1 2])))` gave `3` and `(sum (H (sum (enlist 1))))` gave `1`.
Alone or beside another aggregate these already gave the new values. For
the old value, select the inner value directly without the outer sum:
`(H (sum v))` or `(+ 1 (H (sum v)))` gives `10` or `11` (and `7` filtered)
beside `k: 7`.

Every other outer reducer except `sum` follows the same rule
([#3340](https://github.com/RayforceDB/rayforce/issues/3340)). This covers
`avg`, `med`, `min`, `max`, `first`, `last`, `var`, `var_pop`, `stddev`
and `dev`, and it applies to plain arithmetic such as `(+ (sum v) 1)` as
well as to constructors, over a column or a global vector. The answer is
the same alone, beside `k: 7` and beside `m: (max v)`. With the same four
rows, `avg` and `med` of `(+ (sum v) (sum (enlist 1)))` give `11.0`, and
`min`, `max`, `first` and `last` give `11`. `var`, `stddev` and `dev`
give `0.0`, because the four copies are equal. With `where: (> v 2)` the
values are `8.0` and `8`. With no kept rows, these reducers give what they
give for an empty vector: `0Nf` for `avg`, `med`, `var`, `stddev` and
`dev`, and the value's own null (`0Nl` here) for the others. A vector
keeps its own length, so `avg`, `max` and `med` of
`(+ (sum v) (enlist 1 2 3))` give `12.0`, `13` and `12.0`. `avg` and `med`
of a date or timestamp give a float on every route, as `(avg ts)` does:
with a TIMESTAMP column `ts`, `(avg (+ (max ts) (as 'TIMESPAN 1)))` is a
float beside `k: 7` too. A time duration stays a duration.

Before this change, the standalone constructor answers reduced `v + 1`
row by row, for example `3.5` for `avg`, `5` for `max`, `2` for `min` and
`1.67` for `var`. To get them now, write `(avg (+ v 1))`, `(max (+ v 1))`
and so on. Beside `k: 7`, the old answer with no kept rows was the
arithmetic's own value, `1` for `(+ (sum v) 1)`, and `0.0` for `dev`. To
get it now, select `(+ (sum v) 1)` directly. The old `var` and `stddev`
beside `k: 7` or `w: v` were `0Nf`, the sample variance of one value, and
`avg` there kept a date or timestamp type (`med` failed on it). To get
those now, select the arithmetic alone and apply the reducer to the
one-element column, or use the selected value itself.

**Migration for arithmetic with enlisted rows
([#3342](https://github.com/RayforceDB/rayforce/issues/3342)).**
With `v = [1 2 3 4]`, both `(count (+ (sum v) (sum (enlist v))))` and
its `prod` counterpart now raise `type` even as the only output.
The same applies to arithmetic such as `(sum (enlist (+ v 0)))`.
Each enlisted row holds a vector, which `sum` cannot add as a numeric atom.
With no kept rows, the outer `count` gives `0` and `prod` gives `1`.
For the former standalone answers, use `(count v)` for `4` and
`(prod (+ v v))` for `384`.

An inner `(count (enlist v))` counts kept rows, including through an alias
of `enlist`. So `(prod (+ (sum v) (count (enlist v))))` now gives
`(10 + 4)⁴ = 38416`. With `where: (> v 2)`, it gives `(7 + 2)² = 81`.
An `update` of `v` with that filtered product writes `[1 2 81 81]`.
For the former standalone product of `120`, use `(prod (+ v 1))`.
Beside a column operand the count is four too: `(prod (+ v (count (enlist v))))`
now gives `5 × 6 × 7 × 8 = 1680` (formerly `120`, from a count of one); use
`(prod (+ v 1))` for that answer.
Beside `k: 7`, the outer count and product used to give `1` and `11`.
Use `(count 7)` and `(+ (sum v) 1)` to keep those answers.
To keep the former update calculation that added one to the sum, use
`(prod (+ (sum v) 1))`.

With either inner reduction, `(floor v)`, `(reverse v)`, `(asc v)` and
`(desc v)` read the kept column. Passing `v` through an identity function
first gives the same answer, even if the function has side effects.
For example, replacing `v` inside `enlist` with `(floor v)` still gives
`type` for the inner sum and a product of `38416` for the inner count.
A fixed `take` counts the rows it returns, so `(take v 2)` gives a
product of `(10 + 2)⁴ = 20736`.

In this arithmetic, an effectful helper in `(sum (enlist (F v)))`
runs once on the kept column, even when it is empty. This also applies
inside arithmetic such as `(sum (enlist (+ (F v) 0)))`, under
`(reverse (F v))` or `(floor (F v))`, and to a literal `fn` called on
`v`. An inner count sees all four rows even if `reverse`, `asc` or
`desc` defers computing the vector. In `(at (F v) 0)`, the helper
receives the kept column before `at` picks one cell. Use `(map F v)`
to call it once per cell instead.

The once-per-query rule excludes an additional reduction over the
column **inside** the enlisted argument, such as `(+ (F v) (sum v))`.
Here the standalone query can still call `F` per row: with
`F = (fn [x] x)` in `(prod (+ (sum v) (count (enlist (+ (F v) (sum v))))))`
it gives `120` alone and `11` beside a literal. An argument that
needs a cell also runs per row. For example, with `F = (fn [x] x)` the product
`(prod (+ (sum v) (count (enlist (F (til v))))))` gives `120`,
just as it does without `F`. With a literal identity function in
`(count (enlist ((fn [x] x) v)))`, the inner count is now four.
For the former standalone product of `120`, use `(prod (+ v 1))`.
For `11` beside a literal, select `(+ (sum v) 1)` directly. For the
former update value of `14641`, use `(prod (+ (sum v) (count 7)))`.

A reduction over such a cell, as in `(count (enlist (til v)))`, keeps
its per-cell value beside an independent bound reduction, which still
reads the kept column once. With an effectful identity `F`,
`(prod (+ (count (enlist (F v))) (count (enlist (til v)))))` now gives
`(4 + 1)⁴ = 625` alone, beside a literal or another aggregate and in
`update`, with one call of `F`, and `9` with `where: (> v 2)`. Over no
kept rows it gives `1` and still calls `F` once. It formerly gave `16`
alone with one call of `F` per row (`4` with that filter), and raised
`til`'s `type` error beside a literal. For the former standalone
answers, use `(prod (+ 1 (count (enlist (til v)))))`. An unbound
reduction of a column beside them, as in
`(+ (+ (sum v) (count (enlist (F v)))) (count (enlist (til v))))`,
keeps the ordinary per-row route.

A pure arithmetic helper receives the same count. With
`h = (fn [x] (+ x 1))`, `(prod (h (count (enlist v))))` gives
`625` alone, beside a literal and in `update`. For the former standalone
product of `16`, use `(prod (h (count 7)))` in a select. Beside a literal
it formerly gave `2`, and beside `w: v` the column `[2 2 2 2]`; select
`(+ (count 7) 1)` for either. Likewise `(count (h (count (enlist v))))`
beside a literal or `w: v` now gives `4` per row (formerly `1`); select
`(count 7)` for the former answer. In an `update`, where
`(count 7)` also counts the kept rows, use `(prod (h 1))` or `(prod 2)`. The two counts in
`(prod (+ (count (enlist v)) (h (count (enlist v)))))` both give
four, so the product is `(4 + 5)⁴ = 6561`. Use `(prod 3)` for the
former standalone and update product of `81`. Beside a literal, select
`(+ (count 7) (h (count 7)))` for the former result of `3`.

An index such as
`(at v 0)` picks one cell, so `(prod (+ (sum v) (count (enlist (at v 0)))))`
now gives `14641` both alone (formerly an indexing error) and beside a
literal or `w: v`. The same holds if a helper returns that cell or receives it
and passes it through. For the former answer of `11` beside a literal
or `w: v`, select `(+ (sum v) (count (enlist (at v 0))))` directly.

If `(L)` returns `7` and changes `S` from `sum` to `count`,
`(prod (+ (L) (S (enlist v))))` uses the new binding immediately and
gives `14641`. This also holds when `S` changes from `max` to `count`,
from `list` or a lambda to `enlist` in `(prod (+ (L) (count (S v))))`,
or when one call to `L` changes `R` from `max` or a lambda such as
`(fn [x] x)` to `count` and `S` from `list` to `enlist` in
`(prod (+ (L) (R (S v))))`, on the first call as on later ones. Each head is resolved where the call runs.
For the former standalone result of `4096`, use `(prod (+ (L) (count 7)))`.
For the former result of `8` beside a literal, select `(+ (L) (count 7))` directly.

When such an alias is the only output, the query keeps the route of its
direct spelling. If the direct `(count (list v))` spelling runs per row,
as when `L` ends in an opaque call such as `(eval 7)` or its body is a
single `do` form such as `(fn [] (do (set S enlist) 7))`, the rebound
query runs per row too. Then `L` runs once per
row and the other operands read their own cells. Only the rebound
reduction reads every kept row, evaluating its enlisted argument once.
The reducer is still resolved on each row: if `L` changes `S` from
`count` to `sum` after its first call, `(prod (+ (L) (S (enlist (take v 2)))))`
raises `sum`'s `type` error on the second row.
So with `S` changed from `list` to `enlist`,
`(prod (+ (sum v) (+ (L) (count (S v)))))` gives
`(1 + 11)(2 + 11)(3 + 11)(4 + 11) = 32760` alone, while beside a
literal, or written as `(count (enlist v))`, `(sum v)` reads the
column and the product is `(10 + 11)⁴ = 194481`. Beside a literal and in
`update`, `L` runs once. Such an `L` formerly gave
`(1 + 8)(2 + 8)(3 + 8)(4 + 8) = 11880` alone, `18` beside a literal and
`104976` in `update`. To keep those answers and the same number of calls
to `L` (four alone, one otherwise), count one row in place of `S`:
select `(prod (+ v (+ (L) (count 7))))` alone, `(+ (sum v) (+ (L) (count 7)))`
beside a literal, and use `(prod (+ (sum v) (+ (L) 1)))` in `update`.

If `L` is plain, with its forms written in sequence as in
`(fn [] (set S enlist) 7)`, the direct spelling
reads whole columns: `(prod (+ (sum v) (+ (L) (count (list v)))))` gives
`(10 + 7 + 1)⁴ = 104976` with one call. The rebound query now counts
the kept rows and gives `(10 + 7 + 4)⁴ = 194481` alone, beside a literal
and in `update`, still with one call of `L`. It formerly gave
`(1 + 8)(2 + 8)(3 + 8)(4 + 8) = 11880` alone; for that answer select
`(prod (+ v (+ (L) (count 7))))`. For the former `18` beside a literal,
select `(+ (sum v) (+ (L) (count 7)))`, and for the former update value
of `104976`, use `(prod (+ (sum v) (+ (L) 1)))`.

When `S` keeps its ordinary meaning, the answer and the number of calls
to `L` are those of the direct spelling. With `S` as `list`, its count is
still one, and an `L` that ends in `(eval 7)` runs per row alone. With
such an `L` and `S` as `til`,
`(prod (+ (sum v) (+ (L) (count (S v)))))` gives `19305`, as
`(til v)` does. If `S` starts as `til` and the filter keeps no rows, the
standalone product returns `1` without calling such an `L`: no cell
reaches the call that would change `S`. A plain `L` is called once
there. If `(L)` binds `S` to `max`, `(S (enlist v))` reads as `(max (enlist v))`: the standalone product is
`7920`, and beside a literal or in `update` it raises `type`. Use
`(prod (+ (L) v))` for `7920` in every placement.

On an empty table or when a filter keeps no rows, a direct
`(sum (enlist v))` over a column `sum` admits gives `0` alone and beside a
literal or another aggregate. A projection beside `w: v` stays empty and an
update leaves the column unchanged. To reject empty input explicitly, check
`(count v)` with the same filter before running the query.

A column `sum` refuses, such as a SYM column `x` or a DATE column, is
another matter, and there a physically empty table and a filter that
keeps no rows differ. Inside arithmetic, `(prod (+ 1 (sum (enlist x))))`
raises `type` in every placement: over `(take t 0)`, under a `where:`
that keeps no rows alone or beside another aggregate (formerly `1`
there), beside a literal, beside `w: v` and in an update. A computed
argument such as `(reverse x)`, `(asc x)`, `(desc x)`, `(take x 2)` or a
helper call runs once and is checked the same way, so
`(prod (+ 1 (sum (enlist (reverse x)))))` raises `type` too. A direct
`(sum (enlist x))` output is unchanged: under a `where:` that keeps no
rows it gives `[0]` alone or beside another aggregate such as
`m: (max v)`, as does `(sum (enlist (reverse x)))`, while over
`(take t 0)`, beside a literal, beside `w: v` and in an update it raises
`type`. To tell an empty selection apart before running such a query,
check `(count x)` with the same filter, which gives `0` there.

The direct nesting rules do not extend to arithmetic **outside** both
reductions, an `if` or a helper. For example, `(+ 1 (sum (sum v)))` gives
`11` and `(+ 0 (sum (sum v)))` gives `10` over those four rows. With
`(set tot (fn [x] (sum x)))` and a sibling `k: 7`,
`(sum (tot [2 3]))` and `(tot (sum [2 3]))` both give `5`, while
`(sum (sum [2 3]))` gives `20`.

The same holds when the helper's call is the select's only output, or
sits only beside other aggregates
([#3320](https://github.com/RayforceDB/rayforce/issues/3320)). This covers an
aggregate whose argument is a call of a helper the planner writes in place
(a named or literal `fn`) whose body calls an aggregate, itself or through
another such helper it calls. With `c1` =
`[10 20 30]` and `(set G (fn [] (sum c1)))`, `(sum (G))` sums `G`'s one
value: it gives `60` alone, beside `k: 7` and under `(+ 0 ...)`, `50` with a
`where:` that keeps the last two rows, and `0` when no rows remain.
`(sum (tot c1))` gives `60` too, and with `(set H (fn [] (+ 1 (sum c1))))`,
`(sum (H))` gives `61`. With `(set H2 (fn [] (G)))`, `(sum (H2))` and
`(sum ((fn [] (G))))` give `60` too. Every outer aggregate reads that one value,
as it does beside `k: 7`: `(count (G))` gives `1` and `(prod (G))` gives `60`.
When no rows remain, `(count (G))` still gives `1`, where it gave `0`, and
`(prod (G))` gives `0`, the product of `G`'s one value `0` there, where it
gave `1`; `(var (G))` and `(stddev (G))` give
`0Nf`, and over no row `(var_pop (G))`, `(dev (G))` and `(avg (G))` give `0.0`
where they gave `0Nf`. A helper reading no column keeps its value over no row:
with `(set I (fn [] (sum [2 3])))`, `(sum (I))` gives `5` on an empty table or
filter, where it gave `0`. A vector as long as the table, in the helper's
argument or body, still stands for its kept rows: over `v` = `[1 2 3 4]`
with `where: (> v 2)`, `(sum (tot [1 2 3 4]))` gives `7` and
`(sum (tot (+ v [1 2 3 4])))` gives `14`, and both give `0` when no rows
remain. Other outputs keep their own reduction. The aggregate checks the
value's type as the direct call does: alone, a helper giving a symbol
raises `type`, and a helper giving a string, such as
`(fn [] (first (list "ab" "cd")))`, gives `["ab"]` for `sum`, `avg` and
`prod`, as `(sum "ab")` gives `"ab"`, where it raised `type`. Beside
`k: 7` the symbol is returned as it was before, not refused. On an in-memory table the other aggregates stay on the fused route:
only the kept rows of the columns the helper reads are gathered for its
value. A parted table takes the evaluator, which, as before, gathers every
column the outputs read. Until 2026-12 the
output alone spread that value over the kept rows, giving `180`, `100`, `183`, `3` for the `count` and `216000` for the `prod`.
Beside other aggregates that included a count of a value, such as
`r: (count a)` for a local `a`, the helper's value was spread too: over
`v` = `[1 2 3 4]` with `a` = `[1 2 3]`, `(sum (tot a))` gave `24` and
`(count (tot a))` gave `4`. They now give `6` and `1`, as they do beside
`k: 7`. For the spread total, write the nesting directly: `(sum (sum c1))`
gives `180`. A helper whose body calls no aggregate, such as `(fn [] 5)` or
`(fn [x] (+ x 1))` applied to `(sum c1)`, a call that is not the aggregate's
whole argument, such as `(sum (+ (K) (sum c1)))`, and a helper the planner
does not inline keep the rule of
[an aggregate of a helper call](#an-aggregate-of-a-helper-call) below.

Arithmetic around such a helper call keeps its one value too
([#3377](https://github.com/RayforceDB/rayforce/issues/3377)). When the
aggregate's argument is `+`, `-`, `*`, `/` or `div` over numeric literals
and calls of helpers whose bodies reduce, as above, the arithmetic is
applied once to the helpers' values and the outer aggregate reads the
result as one value, as it would read a helper whose body is that
arithmetic. With `v` = `[1 2 3 4]` and `(set g (fn [x] (sum x)))`,
`(sum (+ 0 (g v)))` gives `10` alone, beside `s: (sum v)` and beside
`k: 7`, and `10` on each row beside `w: v`. `(sum (* 2 (g v)))` gives
`20`, `(sum (+ 1 (g v)))` `11` and `(sum (div (g v) 2))` `5`; with
`where: (> v 2)` they give `14`, `8` and `3`, and with no row kept `0`,
`1` and `0`, the arithmetic on the helper's sum of nothing.
`(count (+ 0 (g v)))` gives `1` and `(prod (+ 0 (g v)))` gives `10`. A literal
`((fn [x] (sum x)) v)`, a nullary `(fn [] (sum v))`, a helper that calls
`g`, and a helper passed as a lambda's parameter behave the same. The
direct `(sum (+ 0 (sum v)))` still gives `40` in every layout. A column or
direct aggregate in another operand, a name such as a global `c` in
`(+ c (g v))`, a helper the planner leaves as a call, such as
`(fn [x] (let q 1) (sum x))`, and a helper whose body reduces nothing keep
their own rules. A local of a helper's or operator's name is read as its
value: a parameter `g` bound to `inc` sums `(+ 0 (inc v))` row by row.

**BREAKING CHANGE (#3377).** When such an output was the select's only
output, or sat only beside other aggregates, the helper's value was
spread over the kept rows: `(sum (+ 0 (g v)))` gave `40`,
`(sum (* 2 (g v)))` `80`, `(count (+ 0 (g v)))` `4` and
`(prod (+ 0 (g v)))` `10000` (`14` for the sum with `where: (> v 2)`).
Beside `k: 7` or a column it already gave `10`. For the spread total, write
the inner reduction directly: `(sum (+ 0 (sum v)))` gives `40`.

For floating-point results, a mixed projection can multiply the inner
value by the row count for `sum` or raise it to that power for `prod`.
A select with no `by:` does the same for a `sum` of one float value,
such as `(sum (sum f))` or `(sum 0.1)`, when every other aggregate in
it is a `count` or an aggregate of one value too; beside an aggregate of
a column, such as `(sum v)`, the copies are still added one by one
([#3530](https://github.com/RayforceDB/rayforce/issues/3530)).
Rounding can differ from repeated addition or multiplication. Near
overflow, one calculation can return null while the other stays finite.

The rule for nested sums does not extend to every outer aggregate.
When no rows pass, `(max (count v))` alone gives `0Nl`, but beside
`k: 7` it gives `0`. Likewise, `avg` and `first` of that count give
`0.0` and `0` beside the scalar instead of their empty-column nulls.

In a select without `by:`, a `do` of one form outside an aggregate's
argument is that form, as the evaluator reads it (see `do` in
[control flow](../language/control-flow.md)): at the root of an output, in a
call's argument, in any argument of `if`, `and` or `or`, in another one-form
`do`, and around any of these. Over the rows `v` = `[1 2 3 4]`,
`(do (sum 5))` is `[20]` and `(do (+ v (sum 5)))` is `[21 22 23 24]`, as
without the `do`; `(+ 1 (do (sum 5)))` is `[21]`;
`(if (> v 2) (do (+ v (sum 5))) 0)` is `[0 0 23 24]`; under
`where: (> v 1)` `(do (+ v (sum 5)))` is `[17 18 19]`. Nested one-form `do`s
no longer raise `limit` for running out of scopes there, as they still do in
`update`, under `by:` and outside a query. A `do` inside an aggregate's
argument keeps its own reading: `(count (do 7))` is the row count (see
below). So does a one-form `do` around a `let`: over `i` = `[3 1 4 1]`,
`(do (let z (sum i)))` is `[9]`. Until 2026-12 such a `do` made the aggregate read its argument
once, as the direct call does, so `(do (sum 5))` was `5` on each row,
`(do (+ v (sum 5)))` was `[6 7 8 9]` and the `if` above was `[0 0 8 9]`
([#3611](https://github.com/RayforceDB/rayforce/issues/3611)).

In a select without `by:` whose other outputs are aggregates, arithmetic
between an aggregate that reads no column and a vector, a literal or a
global, answers as the same select with the aggregate's value written in
its place: with `t` = `(table [i] (list [3 4]))`, `{a: (sum i) r: (+ (sum
(til 3)) [1 2]) from: t}` is `a` `[7 7]` and `r` `[4 5]`, as with `(+ 3 [1
2])`; `[1 2 3]` in place of `[1 2]` gives three rows, `[4 5 6]`, as `(+ 3
[1 2 3])` does; under `where: (> i 3)` it is `[5]`, the kept row. Over
three rows, under a `where:` that keeps fewer than the three, a vector of
any length other than three is the `length` error, as `(+ 3 [1 2])` is
there; a `where:` that keeps every row, or any `where:` over an empty
table, raises no error, and the vector answers as with no `where:`: over
`[3 4 5]`, `where: (> i 0)` gives `a` `[12 12]` and `r` `[4 5]`. Before,
each of these was `select: ragged columns`
([#3644](https://github.com/RayforceDB/rayforce/issues/3644)). An `if`
with a vector arm, and a vector held by a `let` or a lambda's parameter,
answer as before.

Outside the arithmetic between reductions described above, a scalar
argument such as `1` in `(sum 1)` stands for every kept row.
Such a plain scalar still spreads inside arithmetic or an `if` and beside
outputs that read the rows
([#2005](https://github.com/RayforceDB/rayforce/issues/2005)): with `c`
bound to `2` over three rows, `(* (sum c) 2)` is one row, `12` (`0` over no
row), as an aggregate of the rows inside arithmetic is; `{a: (sum c) r: (* a
2)}` is `6` and `12`; `(+ (sum c) n)` adds `6` to each row's `n`, and under
a `where:` keeping two rows adds `4`. For outputs that also read rows,
each of 65 outputs `(+ (sum c) n)`, or of 33
outputs `(+ (+ (sum c) (prod c)) n)`, answers as it does alone
([#2984](https://github.com/RayforceDB/rayforce/issues/2984)). An aggregate
an `if` reaches only past its first test, in an arm or a later test, raises
only when the `if` gets to it, as in the direct call: with `i` = `[3 1 4 1]`
and `s` a SYM column, `(if (> (sum i) 50) (+ (sum s) (sum [1 2])) (+ [1 2] 1))`
is `[2 3]`, with or without a `where:`, and with the test `(> (sum i) 8)` it
raises `type`; before, the select without a `where:` raised `type` either
way ([#2971](https://github.com/RayforceDB/rayforce/issues/2971)). The rest
of a chain, or an `if` in the arm taken, whose test is one value is decided
the same way, so the scalar arm it reaches stays one value: `(if (> (sum i)
50) (+ (sum s) 1) (> (sum i) 5) (+ [1 2] 1) 0)` with `where: (< i 2)` is
`[0]`; a test that reads a row is still read per row. A select
that answers answers as before, the arms' types together: `(if (> (sum i)
5) 7 (avg [1 2]))` is `[7.0]`. A select whose outputs or `where:` have an
effect still computes every such aggregate, so that no effect runs twice.
This holds for an `if` written in the output itself; an `if` inside a named
helper the output calls is still read with every aggregate computed first
(#2971 remains open for that case). Beside outputs that read the rows, an
output holding such an aggregate keeps the shape any output holding an
aggregate has ([#2045](https://github.com/RayforceDB/rayforce/issues/2045)):
when the evaluator assembles it, a vector as long as the kept rows is its
column, and a vector of any other length is the length error. Over three
rows `(take [1] (count t))` beside `a` is `[1 1 1]`, one `1` a row, and
`(take [1] (sum k))` with `k` bound to `3` is the length error;
`(take [1] 3)`, with no aggregate, is `[1 1 1]` in every row. Arithmetic or
an `if` over a vector literal beside such an aggregate is computed from the
aggregate's value: a vector as long as the table is read as its rows and
one of another length is the ragged `domain` error. Under a `where:`
keeping two of three rows, `(+ [1 2 3] (count t))` is `[5 6]`, the kept
rows `[2 3]` plus `3`; `(+ [1 2] (count t))` is the ragged error. An `if`
whose arms read no row, `(if (> (count t) 1) [1 2 3] [4 5 6])`, is its arm
taken, whole, as over the kept rows selected first: the ragged error beside
`a` there, and `[1 2]` for the arms `[1 2]` and `[4 5]`
([An `if` whose arms read no row](#an-if-whose-arms-read-no-row)); before,
it was `[2 3]`, the kept rows of the arm. A vector arm such an `if`
does not take, built only from literals, globals and elementwise builtins
over them, plays no part: over three rows `(if (> (count t) 5) [1 2] 0)`
beside `a` is `[0 0 0]`, the `0` on every row, as with an atom in place of
`[1 2]`; before, it was the ragged error. An arm over 256 plan nodes, or
one with a reduction in it, follows the limits given earlier on this page
([#3163](https://github.com/RayforceDB/rayforce/issues/3163)). `(+ [1 2 3] (count v3))`, with `v3` a global of
three values, is `[4 5]`: `v3` is read as the table's rows, so its count is
the kept rows', `2`, added to `[2 3]`. Before this rule these forms
answered by how the aggregate was spelled: `(+ [1 2 3] (count t))` was the
length error, `(+ [1 2] (count t))` under the `where:` was `[4 5]` and the
`if` beside `a` was `[0 0 0]`, while `(+ [1 2 3] (count v3))` was `[4 5]`
as now. Standing alone under a `where:`, an output whose aggregate reads
such a vector reads the literal over the kept rows too: `(+ [1 2 3] (count
v3))` is `[4 5]`, as beside a column and as `(count a)` with `a` a column
gives, `(+ [1 2 3] (sum v3))` is `[19 20]`, and `(+ [1 2] (count v3))` is
the `length` error; before, the literal kept every row and was added to
the kept rows' count
([#2088](https://github.com/RayforceDB/rayforce/issues/2088)). A name
bound to such a vector in the literal's place is read the same way,
`(+ v3 (count v3))` is `[10 11]`, and so is a dotted name reaching one
through a dict, `(count D.v)` with `D.v` bound to `[7 8 9]`; a dotted
name whose first segment is a column is a field of the row. Everywhere in
a query, a dotted name that reads members of a global dict, `my.U` or
`my.a.b`, is read as a plain global holding that value is: beside a
group's value under `by:` a vector as long as the groups is matched to
them, `(+ (sum v) my.U)` one value per group as `(+ (sum v) U)` is, and
as a row output a vector of another length than the table is the
`length` error, where it was evaluated whole on every row
([#2786](https://github.com/RayforceDB/rayforce/issues/2786)). A path
through a table's column, an accessor (`d.dd`) or a call (`gp.read`), and
a dict read by key (`(at my 'U)`), read as before. A column named `my.U` in
full hides the dict's member
([#3132](https://github.com/RayforceDB/rayforce/issues/3132)). An earlier output named
like the path's first segment hides the global, under `by:` as without it:
the path reads the output's value, its member when the output is a dict
(`(+ (sum v) my.X)` beside `my: (dict ['X] (list 5))` is each group's sum
plus 5, as `(at my 'X)` reads it). If `my: (sum v)` supplies a number
instead, `(count my.X)` raises `domain` with `by:` and `name` without it
([#2790](https://github.com/RayforceDB/rayforce/issues/2790)). Over no
group (an empty table, or a `where:` that keeps no row), an aggregate of
such a path, alone or inside its argument as in `(count (concat [3] my.X))`,
is the empty column of the type each group would give it, as for
`(count (at my 'X))`: `I64` for `(count my.X)` and `(first my.X)` beside
`my: (dict ['X] (list [1 2]))`, `F64` for `(first my.X)` over an `F64`
member. The argument is evaluated once for that type only when it reads no
column and has no effect; otherwise the column stays an empty LIST, and an
output with an effect is not run
([#2793](https://github.com/RayforceDB/rayforce/issues/2793)). Arithmetic
around the aggregate, as in `(+ 1 (count my.X))`, and an aggregate of two
arguments such as `(wavg w my.X)` or `(wsum w my.X)` keep the empty LIST
column, as their `at` spellings do.
With or without `by:`, an output named like the first segment and written after
the one reading the path is not computed yet: the path reads the global
dict, as a plain name does, so `(+ v my.U)` beside a later `my:` is a
value per row
([#2798](https://github.com/RayforceDB/rayforce/issues/2798)). An
aggregate that reads no such vector, `(count t)` or `(sum k)` with `k` an
atom, reads the literal whole when the output stands alone and as the kept
rows beside a column; see
[A vector literal alone or beside a column](#a-vector-literal-alone-or-beside-a-column).
Over a parted table with a `where:`, a select whose aggregate reads a
vector, a name's or a literal's, as an operand of an elementwise call is
not split this way: the vector follows the rule for vectors below, read
against the table's rows, so `(take [1] (count v3))` with `v3` as long as
the table counts the kept rows. When only an output beside the aggregate
reads such a vector, the aggregate takes the count of the kept rows and the
select runs over the partitions (under a `where:` with an effect, over the
rows in memory, the `where:` run once), giving the answer a table in memory
gives.
A null spreads as the aggregate takes it: `(sum 0Nl)` is `0` and `(min
0Nl)` is `0Nl`. Two forms keep the answer they gave before this rule: an
aggregate passed to a lambda or a helper, `(f (sum c))`, whose use of it
shows only when it runs, and an aggregate of a string, which answers as
the direct call for `count`, `first`, `last`, `min`, `max` and `mode` (see
[An aggregate of a string atom](#an-aggregate-of-a-string-atom)). An output that runs a helper
`hx` but names no column, `(+ (hx 1) (sum c))`, keeps its one row alone,
`3`; beside an output the evaluator answers it reads the spread value like
the rest, `7` on each row. A select whose outputs read no row but whose
`asc:` or `desc:` names a column that is no output keeps its answer: `(*
(sum c) 2)` with `desc: n` is `4` on each row, sorted by `n`, and `(count
7)` with `desc: n` is the schema error a one-row answer sorted by a column
it does not hold gives, as `(sum n)` with `desc: n` is.

The generic null `null` is no aggregate's argument:
`(first null)` and `(count null)` raise `type` in a keyless select, and so
does an `if` whose condition is such an aggregate, alone, in a lambda
written in place or in a helper, as the direct call, `update` and `by:`
raise it. Until 2026-12 a keyless select answered them
([#2333](https://github.com/RayforceDB/rayforce/issues/2333)).

The same holds wherever a query reads the generic null, not only where
`null` is written: a global or a parameter holding it, a named helper whose
body reads `null` or such a global, a helper that returns it, and an
aggregate's argument under `by:` that the query computes once, such as
`(count (at (list null) 0))`. With `N` bound to `null`, `(count N)`,
`(update {r: (+ x (first N)) from: t})` and `(select {r: (first (hn)) from:
t})` with `hn` returning `null` raise `type`, in `select` and `update`,
with and without `by:` and over no rows, as the direct call does. Anywhere
else such a name reads as the written `null`: `(nil? N)`, `(type N)` and
`(identical x N)` keep their answers, and `N` alone is the output that
`null` alone is. Until 2026-12 these spellings answered or raised another
error ([#2466](https://github.com/RayforceDB/rayforce/issues/2466)).

`count` of an atom that reads no column is the exception: it counts the
atom, not the rows, since the atom is no column. The atom is a number, a
temporal value, a symbol or a GUID, and the argument is one the query can
know without running user code: written (`(count 7)`), a name bound to such
an atom (a global, a parameter, a `let`), a call of builtins without an
effect over such values (`(count (at V 1))`, `(count (first V))` with `V` a
global vector, `(count (sum c))`), or the same constant at the end of a
multi-expression `do`, as in `(count (do 1 7))`. The query runs the earlier
statements once before it plans. Such a `count` is `1` on every route:
alone, over no row, under `by:` (in every group), in `update`, inside
arithmetic or an `if`, and beside outputs that read the rows.
In a grouped select, a deterministic call that the query evaluates once,
such as `(count (at (rotate [7 8 9] 1) 0))` or `(count (strlen (format "%" 7)))`,
also gives `1` in each group, even after filtering.
For the row count write `(count col)` or `(sum 1)`.
A single-expression `(count (do 7))` keeps its previous answer, the row
count, or `1` beside an output the evaluator answers.

Other non-string atoms count rows, each group's under `by:`. This
includes atoms returned by a helper or computed from its result, as in
`(count (+ (g) 1))`. With `(set g (fn [] (set n (+ n 1)) 7))`, `(count (g))`
counts rows and runs the earlier `set` once. A pure helper such as
`(fn [] 1 (first V))` also gives the row count. The same applies to
`(count (at (rand 1 10) 0))`, `(count (at (guid 2) 0))` and `(count (set m 5))`.

In grouped `select` and `update`, a simple independent assignment such as
`(count (set m (+ m 1)))` runs once even under `(+ 0 ...)` beside a
computed aggregate like `(sum (* v v))`. Both output orders count rows.
If that independent output raises, the deferred assignment does not run.
This deferral does not apply when another output reads `m`, calls an
opaque helper or has effects. In particular, beside `(* 2 (count (g)))`
with the effectful `g` above, the wrapped count can still run the assignment
once per group and give `1` per group in `select`, unlike the bare count.

One exception remains in a keyless select beside a row output such as
`q: (+ v 1)`. There, `(count (h))` with `h` defined as `(fn [] 7)` gives
`1` on each row. With the multi-statement helper above, `(count (g))` gives
the row count on each row, and so does `(count (at (rand 1 10) 0))`, as
below.

Until 2026-12, a multi-statement helper, even a pure one, could
give `1` in `select` and `update`, including a keyless select over no rows
(now `[0]`). Grouped select could also give `1` for a random atom or
the result of `set`
([#3178](https://github.com/RayforceDB/rayforce/issues/3178)).
For a pure helper returning a fixed atom, use `(count 7)` for a constant one.
To keep the effect of `g`, write out its body as
`(count (do (set n (+ n 1)) 7))`. For a draw or assignment, put it first,
as in `(count (do (at (rand 1 10) 0) 7))` or `(count (do (set m 5) 7))`.
A `do` ending in a
helper call or a random atom, such as `(count (do 1 (g)))` or
`(count (do 1 (at (rand 1 10) 0)))`, still counts rows.
This random-source rule applies to statically recognized builtins. A callback
read from a list or supplied through a parameter can still yield one per
group: use the named builtin directly to request row counts.

Without `by:`, a
one-argument aggregate's argument that calls `eval`, `resolve`, `rand` or
`guid` is read the same way whatever the other outputs are: alone, beside `n: 7`, beside a column (on every row), under
`where:` (the kept rows) and in `update`, and the call runs once. An atom
stands for every row: over four rows `(count (eval 'b))` (`(eval 'b)` is the
symbol `b`) and `(count (first (guid 1)))` are `4`, `(sum (eval 5))` is `20`.
Over no row, an empty table or a `where:` that keeps none, the argument
does not run, so an effect or an error in it stays dormant, and the
aggregate is of no value, as alone: `(count (eval (set N 1)))` is `0` and
leaves `N` as it was, `(sum (eval 5))` is `0`, `(first (eval 5))` is null
and `(max (eval 5))` raises `domain`, as `(max (list))` does. `avg` and `med` read one row of it, so a date's is its day
number, as a date column's is: `(avg (eval 2024.01.01))` and
`(med (eval 2024.01.01))` are `8766.0`, also under `where:` (`update`
still gives the date for `avg` and raises `type` for `med`). A function is
one value: `(count (eval +))` is `1`. It is no number: `sum`, `prod`, `avg`,
`med`, `min`, `max`, `var` and `stddev` of `(eval +)` or of an evaluated
lambda raise `type`, alone as beside `n: 7`. A vector is
read whole, one as long as the table too, which `where:` does not filter:
`(count (resolve 'b))` with `b` bound to `[7 8 9]` is `3`, and
`(sum (eval [7 8 9]))` is `24`; so is `(sum (fold + (eval K)))` with `K`
bound to `[7 8 9]`, `72` over three rows, and `(sum (eval (parse "(+ 2 3)")))`
is `15` over three rows: the length of a value says nothing of the rows. A
column the call reads, `(sum (eval (parse "v")))`, is that column's rows. An
atom reduced from the rows is one value, not one a row: where the argument's
run reads a column outside every aggregate in it, an atom it gives is read
as it stands. With `v` holding `[1 2 3 4]`, `(sum (at v (eval 0)))`,
`(count (at v (eval 0)))`, `(count (find v (eval 2)))` and
`(count (in (eval 2) v))` are `1` and `(sum (fold + (+ v (eval 0))))` is
`10`, also through a helper: with `G` bound to `(fn [x] x)`,
`(sum (fold + (eval 0) (G v)))` is `10` and `(sum (at (G v) (eval 0)))` is
`1` (`7` and `3` under `where: (> v 2)`), while `(sum (G (eval 5)))`, which
names no column, is `20`. A column read by a quoted name is that column:
`(sum (fold + (resolve 'v)))` and `(sum (fold + (eval 'v)))` are `10`
(`7` under `where: (> v 2)`) and `(sum (at (resolve 'v) 0))` is `1`, while
`(sum (fold + (resolve 'B)))`, `B` a global `[7 8 9]` no column is named, is
`96`. So is a column read by a name made at run time: what counts is
whether the argument's run actually read a column of the table, not how the
name is spelled. `(sum (fold + (eval (parse "v"))))`,
`(sum (fold + (eval (list 'quote 'v))))`, `(sum (fold + (resolve 0 'v)))` and
`(sum (fold + (resolve 0 (parse "v"))))` are `10` and
`(sum (at (eval (parse "v")) 0))` is `1`, alone and beside `n: 7`, a column
or `(sum v)`. A name that a lambda around the query binds is that binding,
not the column: with `v` a parameter holding `5`, `(sum (eval (parse "v")))`
is `20` over four rows, as in `update`. A name that names no column,
`(eval (parse "K"))` with `K` a global, reads no row: an atom `K` holds
stands for every row, and a vector is read whole, `(count (eval (parse "K")))`
is `2` with `K` holding `[1 2]`. An aggregate's value, `first` and `last` included, is an
atom that stands for every row, and what its own argument read is its own:
`(count (first (distinct (+ v (eval 0)))))` and
`(count (first (eval (parse "v"))))` are `4`, and
`(sum (+ (at (eval (parse "v")) 0) (count (eval 5))))` is `5` in either
operand order. So are a nested query's reads of its own table: with
`u` holding a column `v` of three rows, `(sum (eval (parse "(count (select {y: v from: u}))")))`
is `12` over four rows, as with a table whose column has another name, and
`16` when the nested query reads `t` itself, as `update` gives. A column of
the outer query that the nested query's table does not have is the outer
query's rows: with `X` holding only a column `x`,
`(sum (eval (parse "(fold + (at (select {y: v from: X}) 'y))")))` is `10`
(`7` under `where: (> v 2)`), alone and beside `n: 7`, and so is
`(sum (eval (parse "(fold + (at (select {y: (sum (+ v (eval 0))) from: X}) 'y))")))`,
whose nested aggregate reads the outer `v`. The same holds in a
lambda the text calls: a column the lambda captured is the query's column,
however many names the lambda captures (a table of 66 columns read through
`((fn [] (fold + c65)))` is that column's sum),
so a nested query in its body still reads its own table's column of that
name, `(count (select {y: v from: u}))` is `3` there too. A read in a
body whose error `try` catches is no read when the handler does not see the
error, a plain value or a lambda whose body never names its parameter, and
the body wrote no global: the handler's value stands for every row,
`(sum (try (+ (eval 'v) (raise 'z)) (fn [x] 5)))` and
`(sum (try (+ v (raise 'z)) (fn [x] (eval 5))))` are `20`, as
`(sum (do (eval 'v) 5))` is. Text in the handler's body is data unless
code there may read a name from it (`eval`, `resolve` or a lambda):
`(sum (try (+ (eval 'v) (raise 'z)) (fn [x] (count "hello"))))` is `20`
too. A handler that reads the error reads what the
body raised: `(sum (try (raise (eval 'v)) (fn [x] (fold + x))))` is `10`, as
is a handler returning a global the failed body set from the column. `eval` of a quoted name that no
column has is that symbol, whatever the name holds: with `D` a global
dict of three keys, `(count (eval 'D))` is `4`, the row count, while
`(count (eval (parse "D")))` and `(count (resolve 'D))` read the dict and
are `3`, as `update` gives each.
Only a call that runs counts: one inside a lambda's body,
`(count (type (fn [] (eval 5))))`, or inside a nested query, leaves the
argument as it was, however deep it is written. A quoted form that names
`eval` is still no atom the query knows, since a symbol in it may be
called by name: `(count (first (quote (a (eval 5)))))` is `4` alone and
beside `n: 7`, where `(count (first (quote (a (abs 5)))))` is `1` both
ways. An `and` or an `or` whose arguments before the last are literal
atoms is read like any other call: `(count (and true (eval 5)))` and
`(count (or false (eval 5)))` are `4` alone and beside `n: 7`, and an arm
such an atom skips (`(and false …)`, `(or true …)`) does not run. Other
builtins with an effect are not such a call: `(count (ser v))` and
`(count (println v))` read the column one cell at a time alone, as before.
Known limitations: an argument keeps the reading its own route gives it, so
it can still change with the other outputs, when it holds an `if` or a
dotted name (`(count (eval (if true 5 6)))` is `4` alone and `1` beside
`n: 7`), when it holds an `and` or an `or` with any other guard, the call
in an arm or in the guard itself, so that an arm no row reaches does not
run alone (`(count (or (> v 0) (eval (raise 'x))))` and
`(count (or (> v (eval 0)) (raise 'x)))` are `4` alone and raise `x` beside
`n: 7`, and `(count (and (> v (eval 9)) (set N 1)))` alone leaves `N`
as it was), when the
call runs inside a helper (`(count (gg 5))` with `gg` `(fn [x] (eval x))` is
`4` alone and `1` beside `n: 7`), and when it holds an `enlist` and names a
column (`(count (enlist (+ v (eval 5))))` is `4` alone and `1` beside
`n: 7`). `eval` or `resolve` of a quoted name, `(resolve 'c1)` or
`(eval 'b)`, binds only the column it names, none when no column has the
name, so over a compressed table it decodes that column only, as an
argument with `rand` or `guid` decodes only the columns it names; so does
`(eval 'D)` whatever `D` holds, and `(resolve 'D)` as the aggregate's own
argument, `(count (resolve 'D))`, whatever `D` holds and however many
entries it has, since the aggregate takes its value as data. Anywhere else
`(resolve 'D)` is judged as the bare name `D` is (a name holding a function
or a list binds every column). `eval`
of code the query's text fixes, a `parse` of a literal string, a `quote`
or a `list` of literals (quoted symbols, `(quote x)`, other atoms),
`(eval (parse "c1"))`, `(sum (eval (parse "(take c1 2)")))`, `(sum (eval
(quote (sum c1))))` or `(sum (eval (quote (eval (list (quote sum) (quote
c1))))))`, binds the columns that code may read, as the read ahead of the
code finds them (a helper it calls and an `eval` of such fixed code in it
included), so over a compressed table it decodes only those, as the direct
`(sum (take c1 2))` does, alone, beside `n: 7` and under `(+ 0 ...)`; a
lambda parameter of a column's name, or of `quote`, `list` or `parse`,
still wins. Code the text does not fix may read any column, so every
column is bound for such an argument, alone too: text made at run time,
`(eval (parse (concat "(take c" "1 2)")))`, a list holding a name chosen
at run time, `(eval (list 'sum (pick)))`, code a name holds, `(eval P)`
with `P` a global, and code that itself evals such code, calls `resolve`
or calls a function named by a symbol it computes, `((quote eval) C)`.
The evals of an output are judged together, so a `set` one of them runs
(itself or in a helper) is seen by the code another reads: in `(+ (sum
(eval (quote (do (set Q H) 0)))) (sum (eval (Q "(sum c1)"))))` the second
may run `H`, and every column is bound. The first such query over a compressed table decodes the whole
table, and the time to bind grows with the number of columns. Over a wide
table, evaluate the value before the query. Until 2026-12 a parse of a
literal string bound every column too
([#3281](https://github.com/RayforceDB/rayforce/issues/3281)), and so did
a quote or a list of literals beside another output or under `(+ 0 ...)`
([#3315](https://github.com/RayforceDB/rayforce/issues/3315)). Alone, an argument that reads only the columns it names binds only
those, plain or compressed: `(count (eval 'b))` binds none, however wide
the table. A vector keeps the rule for vectors below, and a quoted symbol, however
written (`(count 'x)`,
`(count (quote x))`), is the row count. A string atom (`(count "abc")`, a
name bound to a string, a string a pure call gives) counts its characters,
`3`, on every route, as `(count (concat "ab" "cd"))` is `4` (see
[An aggregate of a string atom](#an-aggregate-of-a-string-atom)). A
`count` inside a call of a lambda or a helper, `(f (count 7))`, is also
left as written.

Until 2026-12 an output the evaluator answers, such as `n: 7` or a column,
made such an aggregate read the one value: over four rows `(count (eval 'b))`
was `1`, as `(count (and true (eval 5)))` was, `(sum (and true (eval 5)))`
was `true` where it is now `4`, and over no row the argument ran once, so
`(sum (eval 5))` and `(max (eval 5))` were `5` where they are now `0` and
raise `domain`, as alone, and an effect or error in it took place where it
now stays dormant, as alone; `sum` of an atom
it cannot add, `(sum (eval 'a))`, was that atom where it now raises `type`, as
it did alone. Alone, the argument was read once per row: `(count (in (eval 2)
v))` was `4` where it is now `1`, `(count (find v (eval 2)))` raised `type`,
`(count (resolve 'b))`
was `4`, `(count (eval +))` was `4`, and a reduction of a column read by a
quoted name,
`(sum (fold + (eval 'v)))` or `(count (at (resolve 'v) (eval 0)))`, raised
`type` where it is now `10` and `1`, as beside `n: 7`; so did
`(sum (fold + (eval (list 'quote 'v))))` and `(sum (fold + (resolve 0 'v)))`,
and `(sum (fold + (eval (parse "v"))))` raised `name`, all now `10`. Beside
`n: 7`, `(sum (eval (parse "(+ 2 3)")))` over three rows was `5` and
`(sum (fold + (eval K)))` was `24`, now `15` and `72` as alone, and over no
row `(count (at v (eval 0)))` was `1`, now `0` as alone. Alone,
`(first (eval "abc"))` was `"abc"` where it is now `"a"`, and `first` or `last`
of a dict a call gives was the dict where it now raises `type`, as beside
`n: 7`. Beside `n: 7`, a count a nested query in the text gives,
`(sum (eval (parse "(count (select {y: v from: u}))")))`, was `3` over four
rows where it is now `12`, as alone, and the handler's `5` of
`(sum (try (+ (eval 'v) (raise 'z)) (fn [x] 5)))` was `5` where it is now
`20`, as alone, and over no row `(count (find v (eval 2)))` was `1`, its
argument run, where it is now `0`, as alone. Alone, `(count (eval (parse "D")))` with `D` a dict of three
keys was `4` where it is now `3`, as in `update`. Beside `n: 7`, `(avg (eval 2024.01.01))` was the date and
`(med (eval 2024.01.01))` raised `type`; both are now `8766.0`, as alone.
For the value itself, evaluate it before the query;
`(first (eval 5))` gives it only while a row is kept, and null over none
([#3164](https://github.com/RayforceDB/rayforce/issues/3164)).

Under `by:` an atom that `eval` gives an aggregate is spread over each
group's rows in the same way. When the code reads no column, the argument
is evaluated once for the query. Over groups of two, one and one rows `(count (eval 'zz))` is
`[2 1 1]`, as `(count 'zz)` is, `(sum (eval 5))` is `[10 5 5]`, and over a
`where:` that keeps no row the column is empty and keeps the aggregate's
type (`I64` for `count`). An aggregate that does not take the atom's type
refuses it as it refuses such a column, `(sum (eval 'zz))` raises `type`,
also over no rows. A string atom is one value, the whole string in every
group: `(count (eval "zz"))` is `2` and `(count (eval "abcd"))` is `4` in
every group. A row-aligned vector or list that `eval` gives is read by
each group's rows. A parsed `(take v 1)` reading the group's column
already gives the group's collection, so `count` counts that result.
Until 2026-12 an atom other than a string raised `type`
(`at: cannot index sym`), or the `vec_new` error over no rows. A string was
indexed by the group's row numbers as a column: a string shorter than the
rows read raised `domain`, and with one at least as long `count` gave each
group's row count: `(count (eval "abcd"))` over four rows in groups of two,
one and one was `[2 1 1]`
([#3171](https://github.com/RayforceDB/rayforce/issues/3171)).

Under `by:`, a reduction inside `eval` reads each group's rows after
`where:`, including when the code calls a helper. With `v = [5 2 3 4]`
and `w = [1 1 2 3]`, grouped by `w`, `(max (eval (quote (first v))))`
gives `[5 3 4]` (previously `[5 5 5]`). With `(set L (fn [] (last v)))`,
`(max (eval (quote (L))))` gives `[2 3 4]` (previously `[4 4 4]`).
With `v = [1 2 3 4]` instead and `(set H (fn [] (at v 0)))`,
`(sum (eval (quote (H))))` gives `[2 3 4]` (previously `[2 1 1]`).
The first group contributes two copies of `1`. To use the first value
of the whole table in every group, bind `(set x (first (at t 'v)))`
before the query and use `(sum (eval x))`
([#3537](https://github.com/RayforceDB/rayforce/issues/3537)).

Under `by:`, `med` evaluates a row-independent source once even when `eval` gives a list
or a vector shorter than the rows. For groups covering rows 0–1, 2 and 3,
`(med (eval [1 2]))` gives `[1.5 0Nf 0Nf]`. Rows past the end read as null.
Previously, effects in these sources ran twice
([#3190](https://github.com/RayforceDB/rayforce/issues/3190)).

`sum` of a symbol atom that reads no row is that symbol, as the direct
call gives it: a quoted symbol that names no column (`(sum 'I64)`), a name
bound to a symbol, or a call of builtins without an effect that gives one
(`(sum (type [7 7 3]))`, `(sum (at Z 0))` with `Z` a global symbol
vector). `(sum 'I64)` is `I64` in one row alone, under `where:` and over
no row, in each group under `by:`, on each row in `update` and beside an output
that reads the rows, by the builtin's own name, a `let`, a parameter and a
global alias. Until 2026-12 it was spread over the rows as a numeric atom
is, a symbol column that `sum` refuses, a `type` error
([#2698](https://github.com/RayforceDB/rayforce/issues/2698)). A quoted
symbol that names a column still sums the column, and a symbol column, a
symbol vector, or a symbol an `if`, a lambda or a helper gives is still
refused, as before.

In an unsorted keyless `select` with no source column `b` and the builtin `first`
available, `r: (sum 'b)` and `r: (sum (quote b))` give `[b]` after
`b: (sum v)`, even when no rows qualify. Previously the query could raise
`type`, or with `n: 7` the short quote could give the numeric sum. To sum
the earlier output, use `(sum b)` and give any local binding a different
name. To compare symbols, use `(== (quote b) (sum 'b))`
([#3197](https://github.com/RayforceDB/rayforce/issues/3197)).

This rule relies on `first` to return the single symbol. A column named
`first` or a binding that shadows the builtin inside the query disables
this rewrite. A parameter named `first` used only outside the `select`
does not disable it.
For example, with columns `v` and `first`, `{b: (sum v) r: (sum 'b) from: T}`
still raises `type`. Renaming `first` to `spare` gives `r` the value `[b]`.
Sorting by a source column missing from the outputs can bypass the rewrite.
For example, adding `asc: v` and `n: 7` to the query on the renamed table
repeats the numeric sum in `r` for each row, as before.

Inside arithmetic, an `if` or its condition, what `eval` gives an aggregate
shows only when it runs, so its value decides. In `count`, an atom the argument
gives when an `eval` ran while it was evaluated (in an `if`'s condition too)
stands for every row unless the query has no `by:` and the evaluated code
read a column. Then it counts once. A string is one value, and a vector
or a list is counted whole (see the `count` of `eval` itself below). In
`sum`, `prod`, `var` and `dev` a collection is aggregated as
`(prod (eval (quote (+ v 0))))` alone aggregates it, an all-null one under
`by:` included. Code whose value is computed when read,
`(eval (quote (sum v)))`, gives an atom too. Only an aggregate the output
runs around the `eval` reads so, not one in the quoted code: the plain
`(sum (eval (quote (sum v))))` over `v` 1 to 4 is still `10`, as before,
beside any other output too. `(+ 1 (sum (eval (quote (sum v)))))` gives
`11` because the outer sum takes the evaluated `10` once.
An atom an `if` gives from an arm when no `eval` ran,
as in `(+ 1 (count (if true 7 (eval E))))`, keeps the rule above and counts as
`1`; in `(+ 1 (count (if (eval true) 7 8)))` it is the row count. In `sum`,
`prod`, `var` and `dev` over such an argument every atom that is no string or
symbol stands for every row, whichever arm gave it, as a written atom does: `(+
1 (sum (if true 7 (eval 8))))` is `1` plus `7` times the rows. With `by: w`
over groups of 2, 1 and 1 rows `(+ 1 (count (eval 'zz)))` is `[3 2 2]`, `(+ 1
(sum (eval 7)))` is `[15 8 8]` and `(if (> (count 'zz) 1) 1 0)` is `[1 0 0]`;
without `by:` over 4 rows `(+ 1 (count (eval 'zz)))` is `5`. For a repeated
non-null F64 atom, `sum` and `prod` preserve the rounding of the same builtin
over a column of that value. They use bounded scratch even for large groups.
The generic null there raises `type`, as the direct call does. An atom a call
of `rand` or `guid` gives in the argument follows the same rule, each group
drawing its own:
`(+ 1 (count (at (rand 1 10) 0)))` is `[3 2 2]`, and `5` without `by:`.

Under `by:` a `count` whose argument is the `eval` itself reads a vector or a
list the `eval` gives without reading a row by each group's rows: rows past
its end read as null, so the count is the group's row count. This holds
bare and inside arithmetic or an `if`. With `V` `[1 2 3 4]` or `[1 2 3]`,
over groups of 2, 1 and 1 rows `(count (eval V))` and `(+ 0 (count (eval
V)))` are both `[2 1 1]`, and with a `where:` that drops `v` 3 they are
`[2 1]`. The same holds for a collection the `eval`'s code computes,
`(count (eval (quote (reverse V))))`, one its argument computes from globals,
`(eval (take V 1))`, and a dictionary lookup, `(eval (quote (get D 'a)))`
(`get` is `at`). The `eval` runs once a query, as above, and not at all over
no group in arithmetic. The following count values are unchanged:

- a collection computed around the `eval`, `(+ 0 (count (reverse (eval V))))`;
- a string;
- a collection computed from the group's rows, in the `eval`'s code,
  `(eval (quote (distinct (+ v 0))))`, or in its argument, where the group's
  columns are bound already, `(eval (take v 1))` (`[1 1 1]`) or
  `(eval (distinct v))`: it is already that group's and is not read by the
  rows again;
- a select without `by:`.

Inside arithmetic or an `if`, an `eval` inside another `eval`'s code,
`(+ 0 (count (eval (quote (eval V)))))`, or wrapped in a `do`, `(+ 0 (count
(do (eval V))))`, still counts the vector whole, `[4 4 4]`, though its bare
`count` reads the group's rows, `[2 1 1]`.

Until 2026-12, inside arithmetic or an `if` such a vector or list was
counted whole in each group, `[4 4 4]` or `[3 3 3]`. So was a bare `count`
of a collection the `eval`'s code or
argument computes from globals, `(count (eval (quote (reverse V))))`, which
was `[4 4 4]` (`[4 4]` with that `where:`), and `(count (eval (take V 1)))`,
which was `[1 1 1]`
([#3220](https://github.com/RayforceDB/rayforce/issues/3220)). To count the
whole collection, count it before the query, `(set n (count (eval (quote
(reverse V)))))`, and write `n` or `(+ 0 n)`: `[4 4 4]`.

In a select without `by:`, an aggregate whose argument is the `eval` itself,
`(count (eval E))`, runs the code once over the kept rows, as the same
output does inside arithmetic, beside a scalar output and as the direct
text, whatever the code can call: a vector, a list or a string it gives is
aggregated as it stands. An atom counts once if the code read a
column, including a read inside a helper it called. Without a column read,
`(eval (quote 5))` or `(eval (parse "(sum 7)"))` stands for every kept row
alone, beside `k: 7` and under `(+ 0 ...)`.

**Migration for [#3527](https://github.com/RayforceDB/rayforce/issues/3527).**
With `v` equal to `[1 2 3 4]`, `H` defined as `(fn [] (at v 0))` and `S` as
`(fn [] (sum v))`, the following results now agree with the quoted calls
beside `k: 7`. The old values are for the aggregate alone or under `(+ 0 ...)`.

| Expression | Before | Now |
| --- | --- | --- |
| `(sum (eval (quote (H))))` or `(count (eval (quote (H))))` | `4` | `1` |
| `(sum (eval (quote (S))))` | `40` | `10` |
| `(prod (eval (quote (S))))` | `10000` | `10` |
| `(count (eval (quote (do v 5))))` | `4` | `1` |
| `(sum (eval (quote (do v 5))))` | `20` | `5` |
| `(+ 0 (count (eval (quote (at v 0)))))` | `4` | `1` |

Parsed and named code follow the same rule, including beside `k: 7`.
To count kept rows use `(count v)`. To sum a fixed value once per kept row
use `(* 5 (count v))`.

**Migration for [#3593](https://github.com/RayforceDB/rayforce/issues/3593).**
Quoted code that reads no column now stands for every kept row beside
another output too, as it already did alone, under `(+ 0 ...)` and when
parsed or held by a name. With `v` equal to `[1 2 3 4]` and `G` defined as
`(fn [] 5)`, beside `k: 7`:

| Expression | Before | Now |
| --- | --- | --- |
| `(prod (eval (quote (sum 7))))` | `7` | `2401` |
| `(sum (eval (quote (sum 7))))` | `7` | `28` |
| `(count (eval (quote (sum 7))))` | `1` | `4` |
| `(sum (eval (quote (G))))` | `5` | `20` |
| `(prod (eval (quote (sum 7))))` with `where: (> v 2)` | `7` | `49` |
| `(sum (eval (quote (sum 7))))` with `where: (< v 0)` | `7` | `0` |

Quoted code that reads a column, also inside a helper it calls, is
unchanged: `(sum (eval (quote (sum v))))` is still `10`. A lambda parameter
that hides a column is not a column read: in `(fn [v] (select {r: (sum
(eval (quote (sum v)))) k: 7 from: t}))` called with `10` the answer is now
`40`, not `10`. To keep the old single value, bind it before the query,
`(set x (eval (quote (sum 7))))`, and write `r: (first x)`: that gives `7` in
a one-row table beside `k: 7`, also with a `where:` that keeps some rows.
Over no kept row it gives `0Nl`; the old `7` there cannot be kept. Plain
`r: x` is not a replacement: it gives one row per kept row.

Over `v` `[1 2 3 4]`, `(count (eval (quote (take v 1))))` and
`(count (eval (parse "(take v 1)")))` are `1`, also with a `where:` that
keeps some rows; over no row, filtered or an empty table, code that is
quoted, a parsed string or held by a name still runs once, as under `(+ 0
...)`: with `X` `(quote (do (set n (+ n 1)) (take v 1)))`, `(count (eval X))`
is `1` and `n` grows by one. With a global `V`
`[10 20 30]`, `(count (eval V))` is `3` and `(count (eval "abc"))` is `3`;
`(count (eval 'zz))` is still `4`, and `0` over no row. A name in the code
is a binding of the code first (a parameter, a `let`), then a lexical
binding of whoever runs the query, then a column of the table, then a
global: inside `(fn [v] ...)` called with `[7 8 9]`, `(sum (eval (parse
"(take v 2)")))` is `15`, and with a global `v` and no such binding it reads
the column, `3`. Code that reads no column does not choose the route, and
quoted code is evaluated as the whole columns, so `(count (eval (quote
(enlist v))))` is `1`, as under `(+ 0 ...)`, while the written `(count
(enlist v))` still counts the rows.

The code is read ahead, not run, to tell whether it can call an
aggregate and which columns its names may read. A function it calls is
followed into its body, with what the code gives its parameters: with `K` `(fn [x] (take x 1))` and `A` `(fn [f u]
(f u))`, `(count (eval (quote (A K v))))`, `((fn [h] (h v)) K)`, `(do (let h
K) (h v))`, `(do (set g K) (g v))` and `(do (let h (quote (take v 1))) (eval
h))` are all `1`, quoted or parsed, and their effects run once. A parameter
or a `let` of the code is what the code binds there, whatever a global of
its name holds: after `(set x sum)`, `((fn [x] (take x 1)) v)` and `(do (let
x v) (take x 1))` count `1`. A `let` or a `set` gives a name every value it
may bind beside the one the name held (the order they run in is not
followed), so a name that held an aggregate and is called after a `let`
can call one.

Code that can call an aggregate runs once as well, over the kept rows and
over none, quoted, parsed or held by a name, alone, beside `k: 7` in either
order, beside `(sum w)` and under `(+ 0 ...)`: with `t` holding `v` `[1 2 3
4]` and `w` `[1 1 2 3]`, `(count (eval (quote (take w (- (count v) 1)))))`
is `3` and an effect in the code runs once, `2` with `where: (> v 1)`, and
an error the code raises is raised once, over no row too. An atom such code
gives after its run read a column is reduced from the kept rows, one value,
not one a row: `(prod (eval (quote (sum v))))` is `10` alone, beside `k: 7`
in either order, beside `(sum w)` and under `(+ 0 ...)`, as `(prod (eval
(parse "(sum v)")))` is, and `(count (eval (quote (sum v))))` is `1`; with
`where: (> v 1)` they are `9` and `1`. An atom it gives without reading a
column stands for every row:
`(prod (eval (quote (sum 7))))` is `2401` alone, beside `k: 7` and under
`(+ 0 ...)`, quoted, parsed or held by a name, as does one a lambda's `v` or a `let` the output binds gives. Under `by:` an atom still stands for each
group's rows. The columns the code it reaches reads are bound,
quoted or parsed: one it calls or names, `(sum (eval (quote (sum v))))` is
`10`, one in a function it calls, `(sum (eval (quote (G v))))` with `G` `(fn [x] (sum x))` is `10`, one
a closure captured or a helper is given, one a call stored as data names at
its head, `(sum (eval Q))` with `Q` `(list 'G 'v)`, one written as a
function into code the query built, `(sum (eval Q4))` with `Q4` `(list 'at
(list 'map sum (quote (list v))) 0)`, and code a `set` in a function it
calls gives a name: with `changeQ` `(fn [] (set g (quote (sum v))))`, `(sum
(eval (quote (do (changeQ) (eval g)))))` is `10`, and with `changeW` `(fn []
(set g (quote (sum w))))` it reads `w`, `7`. So is code the read cannot
follow, run once with the columns bound as for any output: those code the
text fixes reads, a quote or a list of literals evaluated again, else every
column:
code computed as the query runs, `(sum (eval (list 'sum 'v)))`, a value a call computes then called or
given to `map`, `apply` or another higher-order builtin, `env`, `resolve`, a
nested query, the restricted builtins but `set`, and code whose functions
set one another's names in a chain the read needs more than 32 passes over
the code to settle. With `FS` `(list sum)`,
`(sum (eval (quote (at (at (apply map FS (list (list v))) 0) 0))))`, `(sum
(eval (quote ((fn [h] (h v)) (at FS 0)))))` and, with `change` `(fn [] (set g
(at FS 0)))`, `(sum (eval (parse "(do (change) (g v))")))` are `10`; a
column only such code names, `(sum (eval (quote (eval (list 'sum (as 'sym
"w")))))`, is read too, `7`, as beside a scalar output. A quoted
form in the code, `(do (quote sum) (take v 1))`, is data, and data a name
holds is not read as code. Over a compressed table the code run once decodes
only the columns its names may read, a helper's body included (code the
read cannot follow and the text does not fix decodes every column): `(count
(eval (quote (K2 c1))))` with `K2` `(fn [x] (take x 2))` decodes `c1` alone
of a hundred columns.

Until 2026-12 the bare form ran the code once per kept row: such a count
was the number of kept rows, `4` for each of the counts above over four rows
(`3` with a `where:` that keeps three, `0` over no row), and any effect in
the code ran once per row (not at all over no row); code read per row saw
only the columns the query text names, so parsed code, or code a function
it calls sets, raised `name` for any other (`(sum (eval (parse "(sum
v)")))` among them), and `(sum (eval (parse "(take v 2)")))` raised `type`
beside a lexical `v`
([#3274](https://github.com/RayforceDB/rayforce/issues/3274)). To count the
kept rows, count a column, `(count v)`.

Until 2026-12 code that can call an aggregate, or that the read cannot
follow, written inline as quoted code was still run once per kept row when
the aggregate stood alone or beside a column aggregate such as `(sum w)`:
`(count (eval (quote (take w (- (count v) 1)))))` was `4`, its effect ran
four times (three with `where: (> v 1)`, none over no row), where beside
`k: 7`, under `(+ 0 ...)`, parsed or held by a name the same code ran once
and gave `3`. An atom it gave was each row's: `(prod (eval (quote (sum
v))))` was `24`, `(avg ...)` `2.5`, `(max ...)` `4` and `(count ...)` `4`,
now `10`, `10.0`, `10` and `1`; `(sum (eval (quote (max v))))` was `10`, now
`4`, and `(sum (eval (quote (+ 1 (sum v)))))` `14`, now `11`. Under `(+ 0 ...)` or another call around
the aggregate, and beside `k: 7` there, an atom an `eval` gave after reading
a column stood for every kept row: `(+ 0 (prod (eval (quote (sum v)))))`
was `10000`, `(+ 0 (sum ...))` `40`, `(+ 1 (count (eval (parse "(sum
v)"))))` `5`, now `10`, `10` and `2`, and beside `k: 7` an `eval` of code another
`eval` of the output set, `(+ (sum (eval (quote (do (set Q H) 0)))) (sum
(eval (Q "(sum c1)"))))` with `H` giving `(parse "(sum c2)")`, adds the sum of
`c2` once, not once a row. Over no row code that can call an aggregate, quoted,
parsed or named, was not run, `0` and its effect and error dormant; it now
runs once as under `(+ 0 ...)`: the issue's count is `1` with one effect,
and `(sum (eval (quote (max v))))` is `0Nl`, the max of no value
([#3298](https://github.com/RayforceDB/rayforce/issues/3298)). To aggregate
each row's value, write the code as the output itself, `(prod v)`; to count
the kept rows, `(count v)`.

When the aggregate itself is the output, an `eval` of quoted code inside
the aggregate's computed argument, not the argument itself, runs as the
parsed text does when nothing the argument can run calls an aggregate:
once over the kept rows, alone or beside any other output, and not at all
over no row, so its effect, its error and a random draw in it stay dormant
there. With `w` `[5 6 7 8]` and `E` `(eval (quote (do (set n (+ n 1))
0)))`, `(count (take w (+ 0 E)))` is `0` and `n` grows by one, alone,
beside `k: 7` or a sum and under `where: (> w 5)`; `(count (take w (+ 1
E)))` is `1`; `(sum (take w (+ 1 (eval (quote (do (set n (+ n 1))
1))))))` is `11` (`13` under the `where:`), and `(count (til (eval (quote
(do (set n (+ n 1)) 2)))))` is `2`. Over `(take t 0)` or a `where:` that
keeps no row the count is `0` and nothing runs, a quoted `(raise 'boom)`
included, beside `k: 7` too. This does not extend to an aggregate inside
arithmetic: `(+ 0 (count (take w (+ 0 E))))` still gives `0` over no rows
but runs `E` once, with quoted or parsed code. The argument's other known
limitations above still apply: with an `if` in it, `(count (take w (+ (if
true 0 1) E)))` is still `4` with `n` grown by `4` alone and `0` with `n`
grown by one beside `k: 7`, quoted or parsed.

The whole argument is read ahead once, so a name one part of it sets and
another calls counts. When it can call an aggregate anywhere, written in
it, `(count 'ab)` over a table with a column `ab`, in quoted code, `(eval
(quote (- (count v) 1)))`, or through a name set beside the call, `(+
(eval (quote (do (set H count) 0))) (eval (quote (do (set n (+ n 1)) (-
(H v) 1)))))`, every quoted call in it reads as before. The last gives
`4` with `n` grown by `4` alone, on the first run as on a repeated one and whatever `H` held
before, and `3` with `n` grown by one beside `k: 7`. Code the read ahead
cannot follow, a call of a computed function for one, also reads as
before.

A count of a quoted symbol that names no column, written in the `take` or
`til` itself, counts the kept rows (see above) and is no aggregate the
code calls: `(count (take w (+ (count 'ab) E)))` is `4` with `n` grown by
one, alone, beside `k: 7` or a sum (`3` under `where: (> w 5)`), and over
`(take t 0)` or a `where:` that keeps no row it is `0` and `E` does not
run, a quoted `(raise 'boom)` included. Until 2026-12, beside `k: 7` only,
it ran `E` once over no row and raised its error
([#3378](https://github.com/RayforceDB/rayforce/issues/3378)). To run the
code whatever the rows, run it before the select and use its value: `(set
b (eval (quote (do (set n (+ n 1)) 0))))`, then `(count (take w (+ (count
'ab) b)))`. With a column `ab` the count is an aggregate written in the
argument and reads as before.

Until 2026-12 the aggregate written as the output ran such code once per
kept row when the output stood alone or beside a sum: the counts were `4`
with `n` grown by `4`, or `3` with `n` grown by `3` under `where: (> w
5)`, the `sum` raised `type`, the `til` count was `4`, and `(sum (+ v E))`
ran `E` four times; beside `k: 7` it ran once, but also once over no row,
where an error in it was raised
([#3311](https://github.com/RayforceDB/rayforce/issues/3311)). To run code
once per row, write it in a projection, `(+ 0 E)`, which still runs it
once a kept row and not over no row; an inline `(do …)` in the argument
runs once, over no row too. To keep the old count, count a column,
`(count w)`. The parsed spelling, by: and an argument that can call an
aggregate read as before.

A dictionary lookup can now run fewer times even when its count is unchanged.
For example, set `E` to `(quote (do (set n (+ n 1)) (get D 'a)))`, where
`D` holds `[1 2 3 4]` at `a`. With the three groups above and unchanged `D`,
`(+ 0 (count (eval E)))`, `(first (eval E))`, `(count (reverse (eval E)))`
and similar wrappers including `if` now run `E` once instead of three times.
The wrapped count changes from `[4 4 4]` to `[2 1 1]`; the reverse count stays
`[4 4 4]`. Bare `(eval E)`, `(count (eval E))` and `(sum (eval E))` already
ran once. To run once per group, read a column in the code, for example
`(quote (do (count v) (set n (+ n 1)) (get D 'a)))`.

In `select` under `by:` an `eval` in such an output that reads no row, inside an
aggregate or not, runs in the first group, and the next groups reuse its
value while nothing it may depend on changes: with no such change it runs
once a query, not once a group. A write by another kept `eval` invalidates
a computed result too. A named writer ending its `do` with a literal can
keep that result across another kept write while its code stays the same.
A column reference in the evaluated code or a directly named helper can
force evaluation in every group, even in an untaken arm. For a helper
looked up through a list or dictionary, an actual row read prevents reuse;
a skipped read alone does not. The engine does not scan collections for
possible dependencies.

A write elsewhere in the output also invalidates the result. This includes
setting a global or modifying a named value with `insert`, `upsert`,
`update`, `delete` or `alter`. A named `update` can invalidate the result
even when no rows match, whether or not another name shares the table.
An unmatched `delete` leaves the result reusable. The result also expires when
a `let` in the output or evaluated code changes a binding. Rebinding the
same object does not count as a change. Numeric, temporal, boolean and
symbol atoms also match by type, attributes and scalar representation.
Strings and collections are not compared by contents: binding `"ab"`
repeatedly can reuse the result, while rebuilding it with
`(concat "a" "b")` in each group forces reevaluation. An `eval` that itself
changes a local binding runs again in the next group. Reuse resumes
once bindings stabilize. A `let` that binds the name of the
aggregate or of `eval` itself, in that group or an earlier one, makes the
call the one written: `(sum (eval 7))` after `(let sum f)` is `(f 7)`.
With `c` 0, `(+ (let c (+ c 1)) (sum (eval (quote (+ c 0)))))` is `[3 4 6]`, `c` being 1, 2 and 3, and the `eval` runs
in each group. In `(+ 1 (count (let q (eval E))))` over 3 groups `E` runs
twice, even when it never reads `q`: in the first group, where `q` is still
unbound, and in the second, where `q` is bound for the first time; the third
reuses that value, `q` holding the same. One in an arm no group takes
does not run. State outside the session is not watched: an `eval` that reads a file
a helper writes in each group reads it once. For code to run in each group,
let it read the group's rows, `(eval (quote (do (count v) (f))))`. Over no
group nothing is run: the column of such a `count` is typed as over the rows
(`I64` for `(+ 1 (count (eval E)))`), and one whose type only the value would
show, `(+ 1 (sum (eval E)))`, is an empty list. Until 2026-12 the atom counted
as `1` there, and as one value in `sum`, and over no group the column of such
a `count` was an empty list too
([#3175](https://github.com/RayforceDB/rayforce/issues/3175)).

#### An aggregate of a string atom

`count`, `first`, `last`, `min`, `max` and `mode` of a string atom that
reads no row answer as the direct call outside a query: `count`, `first`
and `last` read its characters, so `(count "abcd")` is `4`, `(first
"abcd")` is `"a"` and `(last "abcd")` is `"d"`, and `min`, `max` and
`mode` give the string itself, `(max "abcd")` is `"abcd"`. The answer is one value whatever the
rows: one row alone, under `where:` and over no row, each group's under
`by:`, and each row's in `update` and beside an output that reads the rows.
It holds for every spelling of the string: written, held by a global (a
dotted name such as `my.s` included), a `let` or a parameter, or given by a call of builtins without an effect that
reads no column, `(first (upper S))`; and of the aggregate: its own name, a
global alias, or a `let` or a parameter holding it. A `let` that rebinds
`first` itself is the function it holds: with `first` bound to `last`,
`(first "abcd")` is `"d"`. No name the user can bind is read for the
answer: a column named `first`, `last`, `enlist`, `count`, `til` or `vector`, or a
`let` or a global rebinding one of them, leaves it as it is. `count` of a one-value `if` whose arms all give
strings, written, held by a global, or the last form of a `do` with an
effect before it, is the length of the string it gives on every route, the
effect run once a query: `(count (if true (do (set n (+ n 1)) "abcd")
"z"))` is `4` alone, under `where:`, beside a column, in each group and in
`update`. So are `first`, `last`, `min`, `max`, `mode`, `sum`, `avg` and
`prod` of a one-value `if` that reads no column and gives a string atom:
one whose arms are all strings as written (a string, a global holding
one, the last form of a `do`, an inner `if` that gives one
([#2787](https://github.com/RayforceDB/rayforce/issues/2787))), or whose tests, each a literal or a call
over globals with no effect, take such an arm, and a global an arm reads
counts only when every call in the `if` is one of pure builtins, a `set`
or `let` of another name aside (a helper, `eval` or a lambda handed to
`map` may set it first). They give the direct
call's value on every route, the effect run once a query. An `if` that
may give a number, a symbol or a vector keeps its route. `(first (if true "abcd" 0))`
and `(first (if GT (do (set n (+ n 1)) "abcd") "z"))` with `GT` true are
`"a"` alone, under `where:`, beside a column, in each group and in
`update`, and `(first (if true "" "z"))` raises `domain`, as the direct
call does ([#2712](https://github.com/RayforceDB/rayforce/issues/2712)).
The rule covers an `if` whose tests read no column. One whose test reads
a column through an aggregate, such as `(if (> (sum v) 5) "abcdefg" "z")`
over five rows, keeps the routes of an aggregate of one value and of an
aggregate holding an aggregate, which answer so. `count` of it is the row
count alone and under `where:` (`5`, `3` over three rows kept), `1` a row
beside a column, and the string's length a row in `update` (`7` on each
row, null on a row a `where:` drops); `first` of it is the whole string
`"abcdefg"` (in `update`, the empty string on a row a `where:` drops). Under `by:` either raises `domain`, as `(sum (sum v))` does
there
([#2759](https://github.com/RayforceDB/rayforce/issues/2759)).
A lambda written in place or a named helper whose body is
such an aggregate gives the same value, a row each, as any of their calls
does. When the direct call raises, the query raises the same error:
`(first "")` is the `domain` error and `(med "z")` the `type` error.

`sum`, `avg` and `prod` of a string that is not empty give the string
itself, as the direct call does: `(sum "abcd")` is `"abcd"`, one value
whatever the rows, alone, under `where:` and over no row, each group's under
`by:`, beside an aggregate, and each row's beside a column and in `update`,
by the same spellings of the string and of the aggregate
([#2718](https://github.com/RayforceDB/rayforce/issues/2718)). No
aggregate gives a string back from a collection under these three, so the
query reads the string through a name of `first` that no program can write,
bind or see: no global holds it, `(env)` does not list it, and a name `sum`
or `first` rebound is the function it holds. Of the empty string they
give the direct call's value too: `(sum "")` and `(prod "")` are `""` and
`(avg "")` is `0Nf`, alone, under `where:`, over no row and in each group,
where until 2026-12 they raised `type`
([#2760](https://github.com/RayforceDB/rayforce/issues/2760)). So do
`med`, `var`, `dev`, `stddev` and `var_pop`: of the empty string `0Nf`,
of any other string the `type` error, as called directly
([#2766](https://github.com/RayforceDB/rayforce/issues/2766)). `all` and
`any` of a string raise `type`, called directly and in a query.

```clojure
(set t (table [k v] (list ['a 'a 'b 'b 'b] [1 2 3 4 5])))
(select {n: (count "abcd") from: t})        ;; n: [4]
(select {n: (first "abcd") from: t by: k})  ;; n: ["a" "a"]
(update {n: (count "abcd") from: t})        ;; n: [4 4 4 4 4]
```

Until 2026-12 the string was one value spread over the rows: alone,
`(count "abcd")` counted the rows (each group's under `by:`), `first` and
`last` gave the whole string, while beside an
output the evaluator answers, inside arithmetic and in `update` the string
was read as its characters. A string column and a string vector keep their
answers. An aggregate other than `count` of a string an `if` gives
depended on how the `if`'s test was written: `(first (if true "abcd" 0))`
was the whole string in a keyless select and `"a"` under `by:` and in
`update`, and `(first (if true "abcd" "z"))` the whole string in `update`
and beside a column, where a test held by a global gave `"a"`.

#### An aggregate of a helper call

In a keyless `select`, an output `(sum (E))` calls a named zero-argument
noncapturing helper `E` once over the kept rows if the planner does not inline it,
even if no rows remain ([#3179](https://github.com/RayforceDB/rayforce/issues/3179)).
A capturing closure can instead contribute its value once, even on empty input.
If `E` returns `5`, four rows give `20`, two give `10` and no rows give `0`,
alone or beside `k: 7`. A returned vector is summed as it stands. Previously
the helper could run once per row when alone and its atom could contribute
just once beside another output. For one contribution regardless of row
count, compute `(E)` outside the query if it needs no columns and use that
value directly. For a separate effect per row, map the helper explicitly
over the filtered rows before summing.

The same call frequency applies to `count`, `prod` and `avg`
([#3369](https://github.com/RayforceDB/rayforce/issues/3369)). Each occurrence
that runs calls the helper once, including under arithmetic such as
`(+ 0 (prod (E)))`. A skipped `if` arm makes no call. Arithmetic operands
run left to right, including when one helper takes a column argument. An
error stops the remaining calls. This rule applies
to calls left intact after helper expansion. For example, use an explicit
`do` as in `(set E (fn [] (do (set n (+ n 1)) 5)))` with `n` initialized
to zero. Separate expressions in the function body can be inlined.
The answers alone and beside `k: 7` are

| Kept rows | `(count (E))` | `(prod (E))` | `(avg (E))` | `(sum (E))` |
| --- | --- | --- | --- | --- |
| 4 | 4 | 625 | 5.0 | 20 |
| 2 | 2 | 25 | 5.0 | 10 |
| 0 (filtered or empty table) | 0 | 1 | 0Nf | 0 |

Beside `w: v` the answer repeats on each kept row. A returned vector
is now reduced once as supplied. For example, if `E` returns `[3]`,
`(prod (E))` gives `3` even over four rows. Return the atom `3` to
contribute it once per kept row.

`count` counts one cell per kept row for an atom, including a string or
generic null. `prod` requires numeric atoms and `avg` also admits temporal atoms.
For `DATE`, `TIME` and `TIMESTAMP`, the average is a float or `0Nf` on
empty input. For example, if `E` returns `2024.01.01`, `(avg (E))` beside `k: 7` used to
pass the date through. It now gives `8766.0` on nonempty input.
A `TIMESPAN` average stays a span. For `(as 'TIMESPAN 5)`, the result
is five nanoseconds on nonempty input and `0Nn` on empty input.
To keep the original atom, call `(E)` outside `select` if it needs no columns.

Both `prod` and `avg` reject symbols, strings and generic null with `type`
after the call, even on empty input. If you relied on a sibling output to pass an
unsupported atom through, call `(E)` directly outside the query when it
needs no columns.

Previously the helper could run once per row alone, and a scalar could
contribute just once beside another output or under arithmetic. To keep one effect per row,
select the rows first and map explicitly. With `v` equal to `[1 2 3 4]`,
this calls `E` twice and gives `25` for a helper returning `5`.

```lisp
(set kept (at (select {v: v from: t where: (> v 2)}) 'v))
(prod (map (fn [x] (E)) kept))
```

If this helper returns an atom that `sum` does not admit, such as a
`SYM`, `STR`, `DATE` or `GUID`, the query raises `type` after that one call,
even on empty input ([#3363](https://github.com/RayforceDB/rayforce/issues/3363)).
Previously, adding `k: 7` or `w: v` could return the atom instead. If `E`
needs no columns and you want its value, call `(E)` directly. To keep the
one-row result with `k: 7`, use `(table [r k] (list (enlist (E)) [7]))`.
A literal `(sum 'abc)` still gives `[abc]` in a keyless projection.

A keyless arithmetic output around `(sum (E))` follows the same rule
([#3323](https://github.com/RayforceDB/rayforce/issues/3323)). With the same
helper returning `5` or `(eval 5)`, `(+ 0 (sum (E)))` gives `20`, `10` or `0`
and `(* 2 (sum (E)))` gives `40`, `20` or `0` for four, two or no kept rows.
Each call runs once, even over no rows. This rule follows arithmetic through
the result arms of an `if`. Comparisons, conditions and calls such as
`(til (sum (E)))` keep their previous behavior. Previously the two arithmetic
expressions gave `5` and `10` regardless of row count. For the old scalar result,
compute `(* 2 (E))` outside the query if `E` needs no columns.
Under arithmetic, `sum` admits the helper's atom as it does alone
([#3560](https://github.com/RayforceDB/rayforce/issues/3560)). If `E`
returns a `DATE`, `TIMESTAMP` or `0Nd`, `(+ 0 (sum (E)))` raises `type`
(`select: aggregation does not admit input type DATE`) after its one call.
This holds beside `k: 7` and over no kept rows, as bare `(sum (E))` raises,
and also for a helper that reads a column, such as
`(fn [] (do (set n (+ n 1)) (first d)))`. Previously the date came back
unchanged. To get the date itself, call `(E)` outside the query, or use
`(first (E))` in place of `(sum (E))`, which gives `[2024.01.01]`.

The same holds when such a helper takes an aggregate of the kept rows as an
argument ([#3348](https://github.com/RayforceDB/rayforce/issues/3348)): in
`(sum (E (sum v)))`, `(prod ...)`, `(count ...)` or a deviation of it, the
arguments are evaluated once over the kept rows, `E` is called once with
them, even over no rows, and an atom it returns stands for every kept row.
With `E` returning one more than its argument over `v = [1 2 3 4]`,
`(prod (E (sum v)))` gives `14641` (one call with `10`), `64` under
`where: (> v 2)` (one call with `7`) and `1` over no rows (one call with
`0`); `sum` gives `44`, `16`, `0` and `count` `4`, `2`, `0`. This holds
alone, beside `k: 7`, beside another aggregate or a column. Because the
planner does not inline `E`, the atom still spreads under arithmetic
such as `(+ 0 ...)` or `(* 2 ...)`. `min`, `max`, `avg`, `med`,
`first` and `last` of such a call also run `E` once and give what they give
of one cell of its value: `11` (`11.0` for `avg` and `med`), `8` filtered
and `1` over no rows. The atom is admitted as a column of it is, alone as
beside `k: 7`, filtered and over no rows, after the one call: `sum`, `prod`,
`avg`, `med` and the deviations of a symbol, a string or a GUID raise
`type`, as do `sum` of a date or timestamp and `prod` of any temporal
value; `min`, `max`, `first`, `last` and `count` of a symbol keep it
(`count` counts the kept rows), and `avg` or `med` of a date gives the
float the column gives (`8766.0` for `2024.01.01`).
A returned vector is aggregated as it stands. An error `E` raises is raised
even over no rows, and a generic `null` it returns is refused with `type`,
as the evaluator refuses it. The argument is the same alone and under
arithmetic: `(count 'ab)` and `(sum (eval 1))` count the kept rows, an
inner `first` or `last` gives the first or last kept value, but an
aggregate of a written atom passes that atom, so `(E (sum 1))` gets `1`
(and `(prod (E (sum 1)))` gives `16`), not the `4` a `(sum 1)` output gives
alone. A name the argument assigns with `set` where it surely runs (in a
`do` or as an earlier argument) and then reads stands for its new value
from the first execution on: `(prod (E (do (set tmp (sum v)) tmp)))` gives
`14641` with one call on `10` every time. A name assigned only in an arm
of `if`, `and`, `or`, `try` or `while` keeps its binding when the query
starts: if it has none, reading it is no row read (it finds the assignment
or fails with `name`); a global as long as the table it may leave alone is
still read row by row. An aggregate in an arm counts even when the arm is
not taken: `(prod (E (if c (sum v) 2)))` with `c` false calls `E` once on
`2` and gives `81` over four rows, alone as beside `k: 7`. However deeply
the aggregate is nested in the argument, `(+ 0 (+ 0 ... (sum v)))`, the
answer is the same. An aggregate inside quoted data or a lambda the
argument passes, such as `(E (quote (sum v)))` or `(E (fn [] (sum v)))`,
is not run by it, so such a call keeps its former answers; nor is a name
assigned inside a helper's body seen. Under `by:` such an output still raises
`domain`. Previously, alone, the helper ran once per row on that row's own
value (`120`, `20` filtered, `1` with no call over no rows; for `min` `2`,
`4` filtered, and with no call over no rows `domain` for `min` and `max`,
`0Nf` for `avg` and `med`, `0Nl` for `first` and `last`) and, beside
another output or under arithmetic, its one value was aggregated once
(`11`, `8`, `1`). For the old one-value answer, select `(E (sum v))`
directly (`11`, one call); for a call per kept row on that row's value,
write `(prod (map E v))` (`120`, four calls); to keep the old empty-input
answer of `min` and the others, test `(count v)` first.

**BREAKING CHANGE (#3548).** A named, noncapturing helper whose arguments
read no row follows the same rule
([#3548](https://github.com/RayforceDB/rayforce/issues/3548)). Each argument
is a literal, a global holding an atom or a vector, or arithmetic of them such
as `(+ 1 0)`. The helper's body runs no other helper and names no column
except through a parameter of the same name. In a keyless `select`,
`(sum (bump 1))` with `bump` returning its argument calls `bump` once, even
over no rows, and its value stands for every kept row. Over `v = [1 2 3 4]`
it gives `4`, `(prod (bump 5))` gives `625` and `(count (bump 1))` gives `4`,
each with one call, alone, beside `k: 7` and under arithmetic such as
`(sum (+ 1 (bump 1)))` (`8`). The same holds for `(bump (+ 1 0))`, and for a
helper `(fn [v] ...)` whose parameter hides the column `v`. Over no rows
`(sum (bump 1))` gives `0` after one call, as `(sum (E))` does. The value is
admitted as above: `(sum (bump 'a))` raises `type` after one call, and
`(min (bump 3))` gives `3` even over no rows. A returned vector is summed as
it stands: a helper returning `[2 3]` gives `5` after one call, and
`(sum (bump [1 2]))` gives `3`; alone, both raised `type` after four calls.
Previously, alone, the helper ran once per kept row (four calls, none over no
rows), and beside `k: 7` its one value was aggregated once (`1`, `5` and
`1`). A helper given a column, a vector as long as the rows the query reads
(the kept rows: under `where: (> v 2)`, `[1 2]` is read row by row and keeps
its former answers, while `[1 2 3 4]` is one value), another helper's call, an
effect, quoted data or a lambda keeps its former route. So does a helper
written in place, and one whose body reads a column or runs another helper.

Inside an `enlist` that builds one cell per kept row, such a helper runs once
per kept row, beside another output as alone:
`(sum (+ (sum v) (sum (enlist (bump 1)))))` gives `14` with four calls, and
`0` with no call over no rows, alone or beside `k: 7`. Beside `k: 7` it gave
`11` (`1` over no rows) with one call. Under `where: (> v 2)`, with a nullary
helper returning its call number, the same shape gives `10` after two calls
(`7` and the cells `1` and `2`), where beside `k: 7` it gave `8` after one. A
pure helper there, such as `id` returning its argument, is summed in bulk as
its expansion is.

To keep the old answers, call the helper once outside the query with
`(set val (bump 1))` and replace the whole output with it.
`(select {r: (sum (enlist val)) k: 7 from: t})` gives the old `1` on populated
and empty input. For the enlist shape,
`(select {r: (+ (sum v) val) k: 7 from: t})` gives the old `11`, and `1` over
no rows. Keep no outer `sum` around it: `(sum (+ (sum v) val))` gives `44`.
For one call per kept row, map the helper over the column:
`(select {r: (sum (map (fn [x] (bump 1)) v)) k: 7 from: t})` gives `4` with
four calls, and `0` with no call over no rows.

Arithmetic **inside** a keyless `sum` follows the same rule when it combines
such calls with atom constants, globals holding atoms or plain reductions
([#3375](https://github.com/RayforceDB/rayforce/issues/3375)).
For example, `(sum (+ 0 (E (sum v))))` and `(sum (* 2 (E (sum v))))`
give `44` and `88`, alone or beside `k: 7`. Each query calls `E` once with
the integer atom `10`. With `where: (> v 2)` the answers are `16` and `32`
(one call with `7`). With no matching rows or an empty table both give
`0` (one call with `0`). Only the final arithmetic result is spread if
it is an atom. A vector is summed as it stands, and an error is raised
before any operand to its right runs. Because the planner does not inline
`E`, the final atom still spreads under outer arithmetic.
`(+ 0 (sum (+ 0 (E (sum v)))))` gives `44` and
`(* 2 (sum (* 2 (E (sum v)))))` gives `176`, alone or beside `k: 7`, with
one call on `10`. With `E` defined as `(fn [x] (+ x 1))`, the planner
inlines it and the first expression gives `11`.
Other reducers of such arithmetic and a sibling reduction
that reads a row through `enlist`, such as `(count (enlist v))`, keep their
existing evaluation rules.

A sibling reduction with an effect of its own that reads no row, such as
`(sum (map M [1 2]))` with an `M` that sets a global, also runs once
([#3552](https://github.com/RayforceDB/rayforce/issues/3552)). With `M`
returning its argument, `(sum (+ (E (sum v)) (sum (map M [1 2]))))` gives
`56`, (11 + 3) × 4, alone, beside `k: 7`, beside `s: (sum v)`, on each row
beside `w: v` and under `(+ 0 ...)`, with one call of `E` on `10` and two of
`M`, in source order. With `where: (> v 2)` it gives `22`, and with no kept
rows or an empty table `0`, still with one call of `E` and two of `M`. An
error `M` raises is raised in every layout, after the calls written before
it. A sibling that reads a row keeps its former route: one that names a
column, a global vector as long as the rows the query reads, an `enlist`, a
lambda written in place, or a helper whose body reads a column or runs
another helper. A literal vector handed to `map`, such as `[1 2]`, is read
whole, not row by row, whatever its length. `update` and `by:` are
unchanged.

**BREAKING CHANGE (#3552).** Alone, the example above gave `26` with four
calls of `E`, each on one cell, and eight of `M`; beside `k: 7` it gave `14`
with one call of `E` and two of `M`, and an `M` raising on its third call
was raised alone but lost beside `k: 7`. For a call of `E` per cell, map it
over the column as a term of its own and count the sibling once per kept
row: `(+ (sum (map E v)) (* (count v) (sum (map M [1 2]))))` gives `26` with
four calls of `E` and two of `M`, alone or beside `k: 7`.

Previously the `+ 0` example gave `14` alone (four calls) and `11` beside
`k: 7` (one call); `(* 2 ...)` gave `28` and `22`, `neg` `-14` and `-11`.
To call `E` once per cell and keep `14`, use `(sum (map E v))`. To keep
the single result `11`, select `(E (sum v))` directly (one call on the
total).

A plain reduction beside the call keeps its one value, as between
reductions: the row count applies once, to the final atom. In
`(sum (+ (E (sum v)) (sum 1)))` the inner `(sum 1)` contributes `1`, so
the outer sum gives `48`, (11 + 1) × 4, alone, beside `k: 7` or beside
`w: v` (every row), with one call on `10`. Because the planner does not
inline `E`, `(+ 0 (sum (+ (E (sum v)) (sum 1))))` still gives `48`.
With the inlined `(fn [x] (+ x 1))` instead, it gives `15`.
With the original `E` and `where: (> v 2)` the sum gives `18`.
`(sum [1])` gives the same, and
`(sum (first v))` adds the first kept value: `48`, or `22` with that
filter. Previously this example gave `18` alone (four calls), `12`
beside `k: 7`, and `15` beside `w: v` or under `(+ 0 ...)`. For the
former `18` write `(sum (+ (map E v) 1))` (four calls); for `12` select
`(+ (E (sum v)) 1)` directly (one call).

A helper the planner leaves as a call whose arguments both hold an
aggregate and read the row outside one, such as `(E2 (sum v) v)` or
`(E3 v (sum v))`, also runs once over the kept rows
([#3364](https://github.com/RayforceDB/rayforce/issues/3364)). The
aggregate argument is the total over those rows and the row argument is
their column. With `(set E2 (fn [x y] (do (set n (+ n 1)) (+ x y))))` over
`v` = `[1 2 3 4]`, `(sum (E2 (sum v) v))` calls `E2` once with `10` and
`[1 2 3 4]` and gives `50`, alone, beside `k: 7`, under `(+ 0 ...)` and in
`update`. A `where:` keeping `[3 4]` makes one call with `7` and `[3 4]` and
gives `21`. No kept rows, or an empty table, make one call with `0` and an
empty column and give `0`. `prod` gives `24024` and `avg` gives `12.5`. The
aggregate reduces a vector the helper returns as it stands. An atom the
helper returns, a number, temporal, symbol or text one, stands for each kept row, unless the helper's body itself
calls an aggregate, which keeps its one value
([#3320](https://github.com/RayforceDB/rayforce/issues/3320)). Only what
the body runs counts: quoted data such as `(quote (sum v))` and a lambda
the body only writes, such as `(fn [z] (sum z))`, do not make it aggregate,
nor does an aggregate run by a helper called in the arguments, such as
`(G v)` with `(set G (fn [x] (sum x)))` in `(A (sum v) (+ v (G v)))`; with
`A` returning `5` after an effect, each of these gives `20` with one call.
A lambda the body calls, `((fn [z] (sum z)) y)`, or a helper it calls
whose body aggregates does count, and gives `10`. A closure,
a helper that captured a value where it was made, such as `C5` from
`(set mk (fn [c] (fn [x y] c)))` and `(set C5 (mk 5))`, is read as one
whose body aggregates: `(sum (C5 (sum v) v))` gives `5`, over no kept rows
too, not `5` for each row. An atom the aggregate
does not admit, such as a symbol or text under `sum`, raises `type`; text
under `first`, `last`, `min` or `max` is its one value, `"abc"`; a null atom
adds nothing, so `sum` of `0Nl` gives `0`. `count` of an atom counts the
kept rows, `0` over none, and `min`, `max`, `avg` and `med` of an atom over
no kept rows give a null. This differs on purpose from a helper given only
aggregates above: over no kept rows `(min (E (sum v)))` with `E` returning
`1` gives `1`, the answer for one cell, because no argument reads a row and
`E`'s one value stands for one cell. `(min (EA (sum v) v))` with `EA`
returning the atom `5` gives `0Nl`, since the atom stands for each of the
no kept rows, while `(min (EV (sum v) v))` with `EV` returning
`(enlist 5)` gives `5`, the one-element vector reduced as it stands; each
makes one call. A vector is never spread: `(sum (EV (sum v) v))` over four
rows gives `5`. To have an atom count once, return it in a vector.
`first` and `last` of a vector the helper returns skip its null cells, as
`first` and `last` do elsewhere in a query: with `EY` returning its row
argument over `v` = `[0N 2 3 0N]`, `(first (EY (sum v) v))` gives `2` and
`(last ...)` `3`, alone, beside `k: 7` and under `(+ 0 ...)`, one call each.
A generic `null` or a dict the helper returns is not such an atom: every
aggregate refuses `null` with `type`, `count` included, and a dict is
reduced as it stands, so `first`, `last` and `sum` of `{a:1}` raise `type`
and `count` of it gives `1`, one call each, alone as beside `k: 7`. To keep
such a value, return it in a vector: with `EDL` returning `(enlist {a:1})`,
`(first (EDL (sum v) v))` gives `{a:1}` with one call, alone and beside
`k: 7`; `(enlist null)` under `first` gives `null` alone, but beside
`k: 7` raises `type`, so for a `null` call the helper outside the query.
One argument that both reduces and reads the row,
such as `(EZ (+ (sum v) v))` with `EZ` returning its argument after an
effect, takes the same route: alone it gave `20` with four calls and now
gives `50` with one call, as beside `k: 7`. The call may also sit under
element-wise builtins or inner aggregates inside the aggregate: the whole
argument then runs once over the kept rows, as beside `k: 7`, however
deeply the call is nested.
`(sum (+ 1 (E2 (sum v) v)))` gives `54`, `(max (sum (E2 (sum v) v)))`
gives `50` and `(sum (sum (E2 (sum v) v)))` gives `200` (the inner `50`
for each of the four rows), each with one call. An inner aggregate reduces
the value the helper returns as it stands, an atom once: with `A`
returning `5`, `(max (sum (A (sum v) v)))` gives `5` and
`(sum (sum (A (sum v) v)))` `20` (the inner `5` for each row), as before
but with one call instead of four; any other helper called in
that argument, such as `(E1 v)` in `(sum (+ (E2 (sum v) v) (E1 v)))`, runs
once over the kept rows with it. A helper whose body aggregates keeps its
one value through such a wrapper too: with `(set S2 (fn [x y] (* x (count y))))`
and an effect, `(sum (+ 0 (S2 (sum v) v)))` gives `40`, as
`(sum (S2 (sum v) v))` does, not `40` for each of the four rows. A call under a special form such as `if`,
or under a builtin that is not element-wise, is not covered. `by:` still calls the helper
once per group. A helper given only row arguments, such as `(E1 v)`, or
only aggregates, such as `(E (sum v))`, keeps its rules. Quoted data and
lambdas are not run by the arguments, so an aggregate or a row read inside
one counts for neither, and such a call keeps the route it had: with `Q`
returning `2` after an effect, `(prod (Q (quote (sum v)) v))` gives `16`
with four calls alone and `2` with one call beside `k: 7`, and
`(min (Q (sum v) (fn [] v)))` over no kept rows gives `2` with one call. The aggregate
applied is the one its name holds before the call: a helper that sets
`red`, the name written as `(red (E2 (sum v) v))`, to another aggregate
does not change the one applied to its result. The rule covers
only a helper left as a call, such as one with an effect: a helper the
planner inlines, such as `(fn [x y] (+ x (at y 0)))` with no effect, keeps
its own rules, where an atom it returns is `44` alone and `11` beside
`k: 7`.

An aggregate reached through a helper the planner inlines counts as one
written in the argument
([#3373](https://github.com/RayforceDB/rayforce/issues/3373)). With
`(set gs (fn [y] (sum y)))`, `(gs v)` is `(sum v)` there:
`(sum (E2 (gs v) v))` calls `E2` once with `10` and `[1 2 3 4]` and gives
`50`, alone, beside `k: 7`, under `(+ 0 ...)` and in `update`; under
`where: (> v 1)` it gives `36` with one call of `9` and `[2 3 4]`, and over
no kept rows `0` with one call of `0` and an empty column. With a helper
`E1` returning its argument after an effect, `(sum (E1 (gs v)))` gives `40`
with one call, as `(sum (E1 (sum v)))` does under the rule for a helper
given only aggregates above; `min` of it gives `10` and `count` `4`. The
same holds for such a helper written in place, `((fn [y] (sum y)) v)`, and
nested, `(gs (gs v))`. Only a call whose expansion does nothing but
aggregate is read so. A helper with an effect, such as
`(fn [y] (do (set m 1) (sum y)))`, is not expanded; one whose body also
reads its argument outside an aggregate, such as `(fn [y] (+ y (sum y)))`,
or only reads it, such as `(fn [y] (+ y 1))`, reads the row; a helper
called with no arguments, a parameter or `let` of the query's caller
that holds a lambda, and a column of the name are not read through. Each
of these keeps the route it had, except that a call that only reads the
row, given to a helper left as a call, now runs that outer helper once
over the kept rows, as beside `k: 7`: `(sum (E2 (gr v) v))` with `gr`
written `(fn [y] (+ y 1))` gives `24` after one call of `E2`, where it
made four ([#3621](https://github.com/RayforceDB/rayforce/issues/3621)).

**Migration for a helper given an inlined aggregate ([#3373](https://github.com/RayforceDB/rayforce/issues/3373)).**
Until 2026-12, alone in a keyless `select`, such a call ran once per kept
row with the inlined aggregate of that row's one cell:
`(sum (E2 (gs v) v))` gave `20` with four calls (`36` was `18` with three
under `where: (> v 1)`, and `0` was made with no call), `(sum (E1 (gs v)))`
`10`, `(min ...)` `1` and `(avg ...)` `2.5`, each with four calls, while
beside `k: 7` the same output gave `50` and `10` with one. Both routes now
agree, and `(sum (E1 (gs v)))` beside `k: 7` gives `40` where it gave `10`.
For the old per-cell answer apply the helper to each cell, as in
`(sum (apply E2 (map gs v) v))` (`20`, four calls); for the atom once, call
the helper outside the query, `(E1 (gs (at t 'v)))`.

**Migration for a helper given an aggregate and a row ([#3364](https://github.com/RayforceDB/rayforce/issues/3364)).**
Until 2026-12, such an output alone in a keyless `select` called the helper
once per kept row with that row's cell for both arguments, because the
inner `(sum v)` read one cell. `(sum (E2 (sum v) v))` gave `20` with four
calls, `14` with two calls under `where: (> v 2)`, and made no call over no
rows. `prod` and `avg` gave `384` and `5.0`. It now makes the one call
described above and gives `50`, `21` and `0`. A helper that branches on a
single cell now sees the whole column. Beside another output, a helper left as a
call that returned an atom and does not aggregate in its body contributed
it once. Now that atom stands for each kept row, as `update` already read
it: with `(set S (fn [x y] (do (set z 1) (+ x (at y 0)))))`,
`(sum (S (sum v) v))` beside `k: 7` or under `(+ 0 ...)` was `11` and is
now `44`, and alone, where `at` raised `type` on a cell, it is `44` too. Every
aggregate reads it so on every route: `prod` gives `14641` (was `11`
beside `k: 7` and under `(+ 0 ...)`), `count` gives `4` (was `1` there)
and `avg` gives `11.0`. A
symbol atom returned there was the result as it stood and now raises
`type`, as alone; a null atom gave a null beside `k: 7` and now gives `0`
under `sum`, and `count` of an atom over no kept rows gave `1` there and
now gives `0`. Beside `k: 7` over no kept rows, `min`, `max`, `avg` and
`med` of an atom gave the atom (`5`, or `5.0` for `avg` and `med`) and now
give a null (`0Nl`, `0Nf`); alone, `min` and `max` raised `domain` there
and now give a null too, and under `(+ 0 ...)` `first` and `last` of the
atom gave it (`5`) and now give `0Nl`, as alone. None of this applies to a
helper whose body aggregates or to a closure, which keep their one value. Beside `k: 7`, `first` and `last` of a text atom
gave its first or last character, `"a"` or `"c"` for `"abc"`, and now give
the whole text `"abc"`, as alone. Wrapped forms alone changed the same way:
`(sum (+ 1 (E2 (sum v) v)))` gave `24`, `(max (sum (E2 (sum v) v)))` `8`
and `(sum (sum (E2 (sum v) v)))` `20`, each with four calls, and now give
`54`, `50` and `200` with one. Alone, text returned under `first` or `last`
gives the same `"abc"` with one call instead of one per row. A helper
returning a generic `null` or a dict gave a value alone, one call per row,
and now raises `type` after one call, as beside `k: 7` it already did:
with `EU` returning `null`, `(count (EU (sum v) v))` gave `4` and
`(first (EU (sum v) v))` `null`, and with `ED` returning `{a:1}`,
`(first (ED (sum v) v))` gave `{a:1}` and `(count (ED (sum v) v))`, now
`1`, gave `4`. To keep a dict, return it in a vector, `(enlist {a:1})`,
which `first` gives back on both routes; for either value, call the
helper outside the query, `(ED (sum (at t 'v)) (at t 'v))` or
`(EU (sum (at t 'v)) (at t 'v))`; for the old `count`, use
`(count v)`. For the old per-row
answer, write the per-row arithmetic directly, as in `(sum (+ v v))`, or
apply the helper to the cells pairwise, as in `(sum (apply E2 v v))`
(`20`, four calls, alone and beside `k: 7`). For the atom once, call the helper outside the query on the column,
`(S (sum (at t 'v)) (at t 'v))`.

A helper the planner does inline whose value is a number written out, an
atom or an atomic call such as `(* x 2)` of such atoms, reading no column
and calling no aggregate, answers as that number written in place, on every
keyless spelling ([#3321](https://github.com/RayforceDB/rayforce/issues/3321)).
With `(set H (fn [] 5))` over `v` = `[1 2 3 4]`, `(sum (H))` gives one row
`20` alone, beside `k: 7` and under `(+ 0 ...)`, `10` with a `where:` keeping
two rows and `0` when no rows remain or on an empty table, as `(sum 5)` does.
`(prod (H))` gives `625` and `(max (H))` `5`, and beside a column `k: v` each
row reads `20`. `(count (H))` still counts the kept rows, `4`, `2` or `0`,
where `(count 5)` is `1`. `by:`, `update`, a helper whose body calls an
aggregate (above), a helper giving a vector, and a helper with an effect or
that the planner leaves as a call keep their rules. A helper giving text is
not covered yet: beside another output its outer aggregate is still lost,
`(count (S)) k: 7` with `S` giving `"ab"` reads `[2 2 2 2]`. Until
2026-12, beside another output or under arithmetic, the outer aggregate was
lost: `(sum (H)) k: 7` gave `[5 5 5 5]`, one row per kept row, `(count (H))`
gave `[1 1 1 1]` and no kept row gave no row. For that per-row value, write
the helper's call without the aggregate, `r: (H) k: 7`.

A helper that takes no argument and whose body is a literal symbol, such as
`(set P0 (fn [] 'abc))`, gives one aggregate row on every keyless spelling
([#3370](https://github.com/RayforceDB/rayforce/issues/3370)): alone, beside
`k: 7`, under arithmetic such as `(+ 0 (count (P0)))`, and in a comparison
with a quoted symbol such as `(== (first (P0)) 'abc)`. Over the same `v`,
`(count (P0))` counts the kept rows as `(count 'abc)` does: `4`, `2` with a
`where:` keeping two rows, `0` when no rows remain or on an empty table.
With `(set b 'abc)`, `(count b)` is still `1`, also in the same `select`:
`{r: (+ (count (P0)) (count b)) k: 7 from: t}` gives `[5]` and `[7]`.
`(first (P0))`, `(last (P0))`, `(min (P0))` and `(max (P0))` give the
symbol `abc`, even when a column, an earlier output or a lambda is named
`abc`, and a null symbol when no rows remain. The call runs once, after
`from:` and `where:`, and no symbol is spread over the kept rows. A filter that rebinds `P0` is seen: its new value
is reduced as the aggregate alone reduces it, and its error is raised. A body
reading a global, such as `(fn [] g)`, keeps its route, and so does an output
beside a source column, `r: (count (P0)) k: v`. Until 2026-12, beside `k: 7` or
under arithmetic, `(count (P0))` gave `[1 1 1 1]`, `(first (P0))` gave
`[abc abc abc abc]` and no kept row gave no row. So did `(last (P0))` and
`(max (P0))` ([#3551](https://github.com/RayforceDB/rayforce/issues/3551)):
`{r: (last (P0)) k: 7 from: t}` gave `[abc abc abc abc]` and `[7 7 7 7]`,
and now gives `[abc]` and `[7]`. For that per-row value,
write `r: (P0) k: 7` for the symbol or `r: 1 k: 7` for the count, and
`r: (== (P0) 'abc)` for the per-row comparison.

A helper that reads a global holding a number, such as `(fn [] (neg abc))`
with `(set abc 4)`, answers the same way, as the number the global holds when
the `select` runs written in place: `(first (N))` and `(min (N))` give one row
`-4` alone and beside `k: 7`, and `0Nl` when no rows remain or on an empty
table, as `(first (neg abc))` does
([#3393](https://github.com/RayforceDB/rayforce/issues/3393)). After
`(set abc 9)` the next `select` reads `-9`. A global holding a vector, a
source column of the same name, which is read in its place, a helper with an
effect, and a global holding text or a symbol keep their rules. Previously,
beside another output, the value was repeated on every kept row, `[-4 -4 -4
-4]` beside `[7 7 7 7]`, with no row when none was kept; `(count (N)) k: 7`
gave `[1 1 1 1]` and `(sum (N)) k: 7` `[-4 -4 -4 -4]`, now `[4]` and `[-16]`.
For the old per-row value, write the helper's call without the aggregate,
`r: (N) k: 7`.

With `N` defined as `(fn [] (neg abc))`, a surrounding interpreted
`(do (let abc 100) ...)` makes `(first (N))` read `100`, just like `(N)`
([#3411](https://github.com/RayforceDB/rayforce/issues/3411)).
The aggregate still gives one row, `[-100]` alone or beside `k: 7`.
Over four rows `(sum (N))` gives `[-400]`, or `[-300]` if three rows pass
`where:`. With `abc` bound to `[10 20 30 40]` and `v` equal to `[1 2 3 4]`,
`(first (N))` gives `[-10]`, or `[-20]` with `where: (> v 1)`, even beside
`k: 7`. A helper returning that vector directly also reduces to one row.
With `abc` bound to `(list 10 20 30 40)`, `(sum (N))` gives `[-100]`.
A dictionary, symbol or string passed to `neg` raises `type` as in a direct
call. A comparison such as `(fn [] (== abc abc))` on two symbols returns a
Boolean, so counting its result counts the kept rows.
A parameter or `let` inside a calling function stays private.
Previously the aggregate could substitute the global `4` and give `[-4]`
for `first`. To keep reading that global, rename the surrounding local
and its uses, for example to `other` in
`(do (let other 100) (select {r: (first (N)) k: 7 from: t}))`.

A helper the planner leaves as a call (one with an effect, or with
statements it does not open), held by a global, by a local such as a
function's parameter, or written as a `fn` in the call, whose arguments only
read the rows, with no aggregate, effect or vector literal in them, runs
once over the kept columns in a keyless `select`, alone, beside a literal or
a column and under arithmetic (`+`, `-`, `*`, `/`, `neg`, `abs` and their
kin, not inside an `if`) alike
([#3365](https://github.com/RayforceDB/rayforce/issues/3365)).
An argument may itself be such a helper's call, its own arguments read the
same way, however deep: each helper then runs once over the kept rows
([#3621](https://github.com/RayforceDB/rayforce/issues/3621)). A helper
whose body aggregates, used as an argument, keeps its own route.
This holds for `sum`, `prod`, `count`, `avg`, `med`, `min`, `max`, `var`
and `stddev`. A vector it returns is reduced as it stands. An atom it returns
stands for every kept row, as a pure helper's does (below). An atom the
aggregate does not admit, such as a symbol or text under `sum`, raises
`type`. With `n` starting at `0`, `E1` written
`(fn [x] (do (set n (+ n 1)) (+ x n)))` and `v` = `[1 2 3 4]`,
`(sum (E1 v))` is `14` after one call on `[1 2 3 4]`. A `where:` keeping
`[3 4]` gives `9` after one call on them. No kept rows, or an empty table,
gives `0` after one call on the empty column. With `F` written
`(fn [x] (do (set n (+ n 1)) (first x)))`, `(sum (F v))` is `4`, the
same as for a helper without the counter, and `(+ 0 (sum (F v)))` is `4`
too. A `count` of any atom it returns, text included, is the kept rows.
An error the helper raises is raised after its one call. `by:`, `update`, `first` and `last`, a helper
the planner writes in place, a zero-argument helper (above) and an argument
holding an aggregate keep their rules. Until 2026-12 such a helper ran once
per row when it was the only output: `(sum (E1 v))` gave `20` after four
calls, and `(sum (F v))` gave `10`. Beside `k: 7` or under arithmetic it
ran once, and its atom counted only once (`1`, and `(count (ST v))` with
`ST` giving `"ab"` counted the text's `2`). To keep one call per row, map
the helper explicitly: `(sum (map E1 v))` is `20` after four calls, and
`(sum (map F v))` is `10`, on every route.
With `n` starting at `0`, `g` written `(fn [x] (+ x n))`, `h4` written
`(fn [x] (set n (+ n 1)) (set z x) x)` and `k` = `[1 1 2 2]`,
`(avg (h4 (g k)))` is `1.5` and `(sum (h4 (g k)))` is `6`, after one call
of `h4`. A `where: (> k 1)` gives `4` for the `sum`, still after one call.
`(avg (h4 (h4 k)))` calls `h4` twice, as the direct
`(avg (h4 (h4 [1 1 2 2])))` does.

**Migration for a helper given another helper's call ([#3621](https://github.com/RayforceDB/rayforce/issues/3621)).**
Until 2026-12, when such a call was the only output, the outer helper ran
once per kept row. Answers change: `(avg (h4 (g k)))` gave `3.0` after
four calls, `(sum (h4 (g k)))` gave `12`, and the `where: (> k 1)` sum
gave `5` after two calls. Call counts change even where the answer does
not: with `E2` written `(fn [x y] (do (set n (+ n 1)) (+ x y)))` and `gr`
written `(fn [y] (+ y 1))`, `(sum (E2 (gr v) v))` over `v` = `[1 2 3 4]`
is still `24`, now after one call of `E2` instead of four. Beside
`k: 7` the answers and counts were already the new ones. To keep one call
per row, map a function over the column that makes both calls for one
cell: `(sum (map (fn [x] (h4 (g x))) k))` gives `12` after four calls of
`h4`, alone and beside `k: 7`.

The same holds when the aggregate is an operand of arithmetic that keeps a
value per row, such as `(+ v (prod (K v)))`
([#3557](https://github.com/RayforceDB/rayforce/issues/3557)). With `K`
written `(fn [x] (do (set n (+ n 1)) 5))` and `v` = `[1 2 3 4]`, it gives
`[626 627 628 629]` after one call, as `update` and the pure `(fn [x] 5)`
do. `(+ v (sum (K v)))` gives `[21 22 23 24]`, and `(+ v (count (K v)))`
gives `[5 6 7 8]`. Until 2026-12 the atom counted once there, giving
`[6 7 8 9]`, `[6 7 8 9]` and `[2 3 4 5]`. To keep that answer, reduce the
helper's value as one row: `(+ v (prod (enlist (K v))))`.

A scalar that a helper the planner does not inline returns stands for every
row too, here and under
`by:`, where it stands for each row of the group: with `hq` giving the
count of its argument in two statements, `(sum (hq v))` over the same four
rows is `16`, `9` over a `where:` keeping three, and under `by:` each
group's count times its rows ([#1576](https://github.com/RayforceDB/rayforce/issues/1576)).
Under `by:` one such helper is the exception: a helper with statements
before a value that aggregates one of its parameters, given the rows for
it, answers each group's direct call, as a closure doing the same does.
With `h2` written `(fn [x] 1 x (sum x))`, `(sum (h2 v))` under `by:` is
each group's sum of `v`, in `select` and in `update`, with and without
`where:`; without `by:` its scalar still stands for every row. Written in
place, or as a helper of one statement the planner opens, `(sum (sum v))`
under `by:` still raises `domain`. Until 2026-12 such a helper's group
value was spread over the group's rows and aggregated again
([#2263](https://github.com/RayforceDB/rayforce/issues/2263)).
`update` spreads a scalar the same way, on every route
([#1682](https://github.com/RayforceDB/rayforce/issues/1682)), and so does
a one-element vector written as a value (a name's, a parameter's, a
literal, or what an element-wise call such as `(* 2 [4])`, `(neg [4])`,
`(as 'F64 [4])` or an `if` gives from such values), as `select` does; a
one-element collection a call computes is aggregated as it stands,
`(sum (take v1 1))`. Over groups of two rows and one,
`(update {r: (sum (* 2 [4])) from: T by: k})` writes `16`, `16` and `8`,
as the select's `[16 8]`, where until 2026-12 it wrote `8` to every row
([#2436](https://github.com/RayforceDB/rayforce/issues/2436)). With `C`
bound to `4`, or to `[4]`, over five rows, `(update {n: (sum C) from: t})` writes `20` to
every row; under a `where:` keeping four rows, `16` to those rows; under
`by:`, each group's `4` times its rows (`8` and `12` for groups of 2 and 3).
Whether an argument is one value is decided by what it gives when it runs,
so every form `select` spreads spreads here: inline code (`(sum (count v))`),
a helper's scalar (with or without arguments), a cast, an `at`, an `if`, a
quoted symbol (`(count 'x)` is the row count). A null scalar gives
`select`'s answers too (`(prod 0Nl)` is null under `by:`). So an aggregate
gives the same value per row or group in `update` as in `select`.
That includes `select`'s refusal under `by:` of an aggregate of an aggregate
of the group: `(update {n: (sum (count v)) from: t by: k})` raises
`domain`.

A vector written as a value — a literal, a global holding one, a global a
single-expression helper reads, or a bound value: a lambda parameter or a
`let`, which hides a column of its name — stands for a column wherever an
aggregate reads its rows: as the aggregate's argument (both arguments of
`wavg`, `wsum`, `cov`, `scov` and `pearson_corr`), through every call in it
that maps that argument element by element, as the source of
`distinct`, as the vector `fold` folds, and as either operand of `filter`,
whose values and mask pair up row by row: `(sum (filter W c))` by `g` sums
each group's values of `W` where `c` holds, as `(sum (filter w c))` does over
a column `w`. A call maps an argument element by element when, as the
builtin is applied there, each element gives one result from itself alone:
arithmetic and comparisons, `if`, `and`, `or`, `not`, `nil?`, binary
`(min W 30)` and `(max W 30)` (the one-argument forms are aggregates), a
cast's value `(as 'F64 W)`, `xbar`, `neg`, `abs`, `round`, `floor`, `ceil`,
`sqrt`, `log`, `exp`, `pow`, `fill`, `div`, `sin`, `cos`, `tan`, `asin`,
`acos`, `atan`, `reciprocal`, `signum`, the date and time parts (`yyyy`,
`mm`, `dd`, `hh`, `minute`, `ss`, `dow`, `doy`), a timestamp's `date` and
`time`, `trunc`'s values, `upper`, `lower`, `trim`, `strlen`, `sym-name`,
`substr`'s, `replace`'s and `split`'s text, the texts of `.emb.tokens`, and
the tested side of `in`,
`not-in`, `like`, `str-find` and `within`. There, in every
aggregate, `count` included, in `select` and `update`, keyless, under
`where:` and under `by:`:

- a vector as long as the table is sliced per group, and filtered by
  `where:` like any column (the table's rows before the filter):
  `(count W)` counts each group's rows, `(count (distinct v))` each
  group's distinct values, `(max (+ W (count x)))` adds each group's
  count to its own slice;
- a one-element vector, like an atom, is spread over the rows: `(sum [7])`
  and `(sum 7)` over ten rows are `70`, and `(count [7])` is `1`, as
  `(count 7)` is, even over a one-row table. Under `by:` the aggregate
  spreads it over each group's rows beside a column too, in a select as
  in an `update`: over groups of two rows and one, `(+ j (sum [4]))` adds
  `8` and `4`, and `(== j (sum [4]))` compares with them. Until 2026-12 a
  select read the vector's own `4` there
  ([#2292](https://github.com/RayforceDB/rayforce/issues/2292)). An atom a
  call computes there spreads too, as the aggregate alone spreads it:
  `(+ 0 (sum (at [4 5] 0)))` by `k` is `[8 4]`, as `(sum (at [4 5] 0))` is,
  where it was `[4 4]`
  ([#2436](https://github.com/RayforceDB/rayforce/issues/2436));
- a vector of any other length is aggregated whole, as the direct call
  aggregates it and as a computed collection such as `(sum (til 3))` is
  (see below): over ten rows `(sum [1 2 3])` is `6` and `(count [1 2 3])`
  is `3`, one value, under `by:` each group's, and `(max (* 2 V))` with `V`
  bound to `[1 2]` is `4`. This holds where the argument reads no row:
  literals, vectors and atoms held by names, and builtins over them. An
  argument that also reads the rows, `(count (+ v [1 2]))`, is still the
  `length` error. Until 2026-12 every such vector was the `length` error
  ([#2360](https://github.com/RayforceDB/rayforce/issues/2360)); over an
  empty table nothing of the vector is read: `(count (til 0))` and a bound
  empty vector both count `0`. A `concat` of such operands is the vector
  it makes, measured as a whole: over four rows `(first (concat [7 7 3]
  [7 1]))` is `7`, and `[7 7]` by a key of two groups, as the direct call
  and a global alias of `concat` give. As the output of a keyless select
  under `where:` it is that vector whole, `[7 7 3 7 1]`, as `except` of
  such operands is. Until 2026-12 the name `concat` gave the `length`
  error in both places, where its alias answered
  ([#2621](https://github.com/RayforceDB/rayforce/issues/2621)). Written
  with literals, it is that vector whole at any length, as a computed
  collection is: `(concat 1 [7 1 3])` over four rows is `[1 7 1 3]` under a
  `where:` keeping two, where it was read as a column (`[1 1]`), its `sum`
  by a key of two groups is `[12 12]`, and over a table of no rows
  `(sum (concat [7 7 3] [7 1]))` is `25`, where it was `0`
  ([#2679](https://github.com/RayforceDB/rayforce/issues/2679)).

The rule is by length alone: over a three-row table with `g` `[a b b]`,
`(sum [1 2 3])` by `g` is `[1 5]`, while over ten rows it is `6` in every
group. A list is never read this way: a name holding one is one whole
value (see above). A vector meant as one whole value that happens to be as long as the
table is read as a column too; read it through a call that takes it whole,
`(sum (raze W))`, or a helper of several statements. An earlier output's alias is that output, not a vector of
the same name: in `{W: (* x 2) s: (sum W)}` the sum reads the projected
`W`. A helper's global is never an alias.

In a `select` without `by:`, an outer aggregate can read the whole collection
returned by `take` even when its size is an aggregate of a literal vector
of another length. Over four rows, `(count (take w (sum [1 1])))` is `2`.
With a parameter `v` holding `[7 8 9]`, `(count (take v (count v)))` is `3`,
even if the table has a column named `v`. Before #3296 both counts were
`4` alone or beside a sum, though adding `k: 7` gave `2` and `3`. A sum
of the result, `(sum (take w (sum [1 1])))`, now sums the two values
instead of raising `type` for a numeric column `w`. To count the kept
rows instead, count a column, `(count w)`
([#3296](https://github.com/RayforceDB/rayforce/issues/3296)).

The same holds when the size is the count of an atom (a string, a number)
or an aggregate of a `concat` of literal or local vectors. Over four rows,
`(count (take w (count "ab")))` and `(count (take w (sum (concat [1] [1]))))`
are `2`, `(count (take w (count 7)))` is `1` and
`(count (take w (count (concat [1] [1 1]))))` is `3`: alone, beside `k: 7` or
beside a sum, filtered, and over no rows, as `(count (take w 2))` is. Before
#3303 the first three were the number of rows kept when alone or beside a sum
(`4`; `3` under `where: (> v 1)`; `0` under `where: (> v 9)`; over
`(take t 0)`, `0` for the string and number counts and already `2` for the
`concat`), though adding `k: 7` gave `2`, `2` and `1`. The `concat` count was
`4` alone or beside a sum and `3` with `k: 7` or under a filter. With `w`
`[5 6 7 8]`, `(sum (take w (count "ab")))` is now `11` and
`(sum (take w (count 7)))` `5` instead of raising `type`. The source and the
size still run once. Code that relied on the old count got the number of rows
kept: count a column instead, `(count w)`
([#3303](https://github.com/RayforceDB/rayforce/issues/3303)).

A quoted symbol's count is not such an atom: inside a `select` it is the
number of rows kept, however written, there too. Over four rows
`(count (take w (count 'ab)))` and `(count (take w (count (quote ab))))` are
`4` alone, beside `k: 7` or beside a sum, in either order; `3` under
`where: (> v 1)`, `0` over `(take t 0)`, and each group's row count under
`by:`. `(sum (take w (count 'ab)))` with `w` `[5 6 7 8]` is `26` and
`(count (til (count 'ab)))` is `4`. Until 2026-12, alone or beside a sum,
the count was the direct call's `1` (over no kept row, `1` for `'ab` and
`0` for `(quote ab)`): those counts were `1` and the sum `5`, while
beside `k: 7` they already were the rows. The direct call outside a query, `(count 'ab)`, is still `1`. To
count the symbol as one value, bind it to a name first: with `ab` set to
`'zz`, `(count (take w (count ab)))` is `1` in every arrangement, as
`(count (take w 1))` is. A column named `ab` is read by `'ab` as before
([#3308](https://github.com/RayforceDB/rayforce/issues/3308)).

This holds also when the bound holds an `eval` or a `rand` beside the
quoted count. With `w` `[5 6 7 8]`,
`(count (take w (+ (count 'ab) (eval (quote 0)))))`, with `(eval (parse "0"))`
or `(eval 0)` too, is `4` alone, beside `k: 7` or beside a sum, `3` under
`where: (> w 5)`, `0` over no rows and each group's row count under `by:`.
`(count (take w (+ (* 10 (count 'ab)) (count (eval 1)))))` is `44`, the
projection of its bound, and `33` filtered;
`(count (take w (+ (* 10 (count 'ab)) (* 0 (first (rand 1 1000000))))))`
is `40` and `30`. Until 2026-12 the quoted count in such a bound was the
direct call's `1` outside `by:`, so these were `1`, `14` and `10`. Only the
quoted count changes: the `eval`, `rand` or `guid` beside it runs as often as
before and draws the same random numbers, a branch not taken still runs
none, and the first error raised is the same. Code an `eval` runs is not
looked into: `(count (take w (eval (quote (count 'ab)))))` is as before.
`(til (+ (count 'ab) (eval (quote 0))))` counts the rows kept too, and
`(sum (take w (+ (count 'ab) (eval (quote 0)))))` sums them, `26`, as
without the `eval`. The quoted count is read so anywhere inside the `take`
or `til` call, in the data as in the bound:
`(sum (take (+ w (count 'ab)) (+ 2 (eval 0))))` is `19`, as without the
`eval`, where it was `13`, and also `19` under `where: (> w 5)`, where it
was `15`. An aggregate nested inside the `take` counts the quoted symbol
as the rows kept too, but this is no promise that a bound with an `eval`
gives what it gives without one: `(count (take w (sum (+ (count 'ab) w))))`
is `42`, and `42` also with `(eval 0)` added to the sum's argument, where
that was `30`; `(count (take w (sum (+ (count 'ab) (eval 0)))))` is `16`,
not the `4` of the same text without the `eval`, as
`(count (take w (sum (+ 4 (eval 0)))))` already was, since the `eval`
spreads the value over the rows. Outside a `take` or a `til` call an
aggregate's own argument keeps the direct call's `1` with an `eval` as
without one, so `(sum (+ (count 'ab) (eval (quote 0))))` is `4` and
`(avg (+ (count 'ab) (eval (quote 0))))` is `1.0`, as before. To keep the
old count of one inside a `take` or a `til`, bind the symbol to a name
first, as above
([#3310](https://github.com/RayforceDB/rayforce/issues/3310)).

Lookups and sets are read whole: neither side of a lookup is sliced unless
it is a column. The source and the index of `at` (`(sum (at W [0 1]))`,
`(sum (at W I))` with `I` a table-length vector), the list and the needles
of `find`, the breaks and the values of `bin` and `binr`, the set of `in` and
`not-in`, the pattern of `like` and `str-find`, the bounds of `within`, and
the operands of `concat`, `raze`, `take`, `asc`, `reverse` and every other
call that does not map element by element are the whole vector, the same
in every group. To index per row, put the index in a column:
`(sum (at W i))` with `i` a column reads `W` at each row's index. A helper
whose body reads a column, itself or through another helper, reads the
rows: `(count (distinct (f)))` with `f` = `(fn [] y)` counts each group's
values of `y`. In a projection, an output with no aggregate, a vector as
long as the table in those positions is a column too (#1760): `(date W)`
gives one date per row, as `(date ts)` and `(dd W)` do, plain, under
`where:` and `take:`, in a nested select, under `by:`, under a constructor
or `type` (`(list (date W))` is `(list (date ts))`), through a helper
`(h W)` whose body reads its parameter only there, and through such a
helper in an aggregate, `(first (h W))` by `k`. This is for the builtins a
projection calls row by row (`date`, `time`, `split`, `.emb.tokens`); others
such as `(+ W 1)` or `(dd W)` are evaluated over the whole vector, which is
already the column's answer. A vector written in place as long as the table
is read the same way. A helper whose body has an effect (a `set`), or
rebinds, calls or passes on its parameter, keeps the whole vector for such a
builtin: given `W`, `(date (h W))` reads `W` whole, as before. That rule is
the row-by-row builtins' only; a helper handed `W` that `+` or another
builtin reads elementwise answers as its body written in place, beside an
output that leaves the select to the evaluator too
([#2754](https://github.com/RayforceDB/rayforce/issues/2754)). The two contexts side by side, over a
table of `n` rows:

| vector in a row position | in an aggregate, `fold` or `filter` | in a projection |
|---|---|---|
| as long as the table (`n` values) | a column | a column |
| one value | spread over the rows | the per-row reading: each row's cell is the call of the whole vector |
| any other length | the `length` error, or, where the argument reads no row, the vector read whole (see above) | the per-row reading, as above |
| a list | one whole value | one whole value |

```lisp
(set t (table [g x] (list [a a b b b c c c c c] (til 10))))
(set W (* 10 (til 10)))
(select {s: (sum W) by: g from: t})
; g s
; - ---
; a  10
; b  90
; c 350
(select {s: (sum W) by: g from: t where: (> x 2)})   ; s [70 350]
(select {s: (count W) by: g from: t})                ; s [2 3 5]
(select {s: (count W) from: t where: (> x 4)})       ; s [5]
(update {s: (sum W) from: t where: (> x 4)})         ; s [0N 0N 0N 0N 0N 350 350 350 350 350]
(select {s: (sum [1 2 3]) by: g from: t})            ; s [6 6 6]
(select {s: (count [1 2 3]) by: g from: t})          ; s [3 3 3]
((fn [v] (select {d: (count (distinct v)) by: g from: t})) [1 1 2 2 3 3 4 4 5 5])
; d [1 2 3]
```

A computed argument that reads no column — `(til 5)`, `(at [1 2 3] 0)`, an
expression of constants, a call of a single-expression helper included — is
evaluated once for the whole query, not once per row or per group, so a side
effect in it runs once. In a select without `by:`, such an argument whose value
is a vector as long as the table is then read as that vector written in place:
beside a column, `(+ v (til 4))` over four rows is `(+ v [0 1 2 3])` and
`(+ v (at T2 'a))` with a global table `T2` is `(+ v [10 20 30 40])`, a value
per row as the direct call and `update` give, under `where:` and `take:` too.
A `let` of such a value in a `do` counts, as does a lambda written in place
around one, and a dotted read such as `T2.a`
([#2643](https://github.com/RayforceDB/rayforce/issues/2643)). An output that
is such a call by itself keeps its route, and a call that holds an aggregate or
a literal symbol naming an output is not one. A vector as long as the table that a helper's
body reads elementwise, a literal or a global, is read the same way when
another output leaves the select to the evaluator: beside `(enlist v)`,
`(h v)` with `h` bound to `(fn [x] (+ x V))` is `(+ v V)` written there, a
value per row, where each row read the whole vector
([#2754](https://github.com/RayforceDB/rayforce/issues/2754)). How deep
the vector sits in the output does not matter: with `v` `[1 2 3 4]`, `w`
`[40 10 30 20]` and `Y` bound to `(fn [x y] y)`, beside `k: 7` under
`where: (> w 20)`, `(sum (map Y v B))` with `B` `(+ 1 [1 2 3 4])` or a
global `[2 3 4 5]` under 200 `(neg ...)` wrappers is `[6]` in two calls of
`Y`, as under two wrappers, where from 62 wrappers on (63 around the
global) it read every row, `[14]` in four calls
([#3444](https://github.com/RayforceDB/rayforce/issues/3444)). A query
nested deeper than the evaluator has room for raises `limit`. However many
such vectors the outputs read, each is read so: from 16 in one output, or
17 across the outputs, every output read every row, a shallow one beside
them included. Over a
parted table each is read partition by partition, as a column of it, so
the columns no clause reads are not flattened first. A vector
`reverse`, `asc`, `desc` or `distinct` makes counts as such a computed
vector: `(+ v (reverse V))` under `where:` reads the kept rows of it, where
it raised `length`. A helper reading a global vector elementwise answers
as its body written in the output in a keyless select too, an output alias
handed to it included: `(h s)` with `h` bound to `(fn [x] (reverse (+ x V)))`
is `(reverse (+ s V))` written there
([#2771](https://github.com/RayforceDB/rayforce/issues/2771)). Such a
vector, or a global the helper reads, is read ahead only when no clause of
the query can set a name it reads first: a `set` of another global, in
`where:`, `by:` or an output, leaves it so, while a `set` of that name, or
a call that may set any (a helper with an effect, a builtin that runs
code), keeps the order the evaluator reads them in. A dotted name,
`my.U`, counts with each name it is read through: a `set` of `my`, or of
`my.a` for `my.a.b`, keeps that order too
([#2792](https://github.com/RayforceDB/rayforce/issues/2792)). A helper with several statements is not inlined;
one whose statements before its value bind nothing but a `let` of a pure
expression and name no parameter is written in place as a `do` of its
statements and answers as its body written in place, so under `by:`
`((fn [x] 1 (count x)) [1 2 3])` is `3` in every group, as `(count [1 2 3])` is
([#2074](https://github.com/RayforceDB/rayforce/issues/2074),
[#2092](https://github.com/RayforceDB/rayforce/issues/2092)). A helper of
one statement whose value aggregates an atom written in it, or an atomic call
over such atoms, answers as that body written in place too: with `h` bound to
`(fn [x] (sum 5))`, over four rows `(h i)` is `[20]`, as `(sum 5)` is, `[10 10]`
under a `by:` of two groups of two, `[20 20 20 20]` in an `update`, and over
no rows `[0]`; beside a row output it stands for every row, as `(sum 5)` does.
An aggregate of a global, a vector or the argument keeps its call
([#2552](https://github.com/RayforceDB/rayforce/issues/2552)). Any other,
given no argument that reads the rows, runs once per group; given one, it
is called once over the whole table unless one of the exceptions in
[Running functions under `where:`](#running-functions-under-where) sends it
per group. A collection it
returns is aggregated as it stands, as outside a select, and gives the same
value in every group; a scalar stands for every row, as `1` does in
`(sum 1)`, which counts the rows:

```lisp
(select {s: (sum (til 5)) by: g from: t})        ; s [10 10 10]
(select {s: (count (til 5)) by: g from: t})      ; s [5 5 5]
(select {s: (sum (at [1 2 3] 0)) by: g from: t}) ; s [2 3 5], the group sizes
```

The two rules answer differently for equal values where the vector has one
value or as many as the table: over the ten rows above,
`(sum (take [7 8] 1))` is `7` while `(sum [7])` is `70`, and
`(sum (til 10))` is `45` while `(sum W)` is each group's slice. A vector of
any other length answers alike either way: `(sum (til 3))` and
`(sum [0 1 2])` are both `3`.

Under `by:`, a `map` the query computes follows the literal's rule by
length. When the collection it gives is as long as the table, it is
sliced per group like a column. At any length no rows have, it is
aggregated whole and every group gets the same value. With `v`
`[1 2 3 4 5 6]`, `w` `[1 1 2 2 3 3]` and `id` bound to `(fn [c] c)`:

```lisp
(select {r: (sum (map id [7 8])) from: t by: w})                ; r [15 15 15]
(select {r: (sum (map id [7 8 9 10 11])) from: t by: w})        ; r [45 45 45]
(select {r: (avg (map id [7 8])) from: t by: w})                ; r [7.5 7.5 7.5]
(select {r: (sum (map id [7 8 9 10 11 12])) from: t by: w})     ; r [15 19 23]
(select {r: (sum (map id [7 8])) from: t by: w where: (!= v 3)}) ; r [15 15 15]
```

Until 2026-12 the group's row ids read it, with nulls past its end:
`(sum (map id [7 8]))` was `[15 0 0]`
([#3578](https://github.com/RayforceDB/rayforce/issues/3578)). A `map`
that reads a column, such as `(map id (distinct v))`, runs over each
group's rows as before. A source that is itself an `eval` call keeps its
own rule (see above): `(sum (eval [7]))` by `w` is still `[7 0 0]`.

Under a `where:` that drops rows, two lengths still differ from the
literal. A `map` as long as the kept rows is read as a column of them, by
the kept rows' ids. A `map` as long as the table before the `where:` is
read by the kept rows' ids too, where the literal is filtered first. A map
that reads a column has the same lengths, and the two cannot be told
apart. Under `where: (> v 2)`, `(sum (map id [7 8 9 10]))` and
`(sum (map id [7 8 9 10 11 12]))` are both `[15 19]`. The literal
`[7 8 9 10 11 12]` gives `[19 23]` there, and `[7 8 9 10]` gives `[34 34]`.
To read such a `map` whole, wrap it in a call that takes it whole:
`(sum (raze (map id [7 8 9 10])))` is `[34 34]` there.

The probability of `quantile` and `percentile` is not a source: it is one
value for the whole aggregate, as the builtin's second argument is. It is
evaluated once over the rows the aggregate reads, each group's under `by:`
and the rows `where:` keeps in a keyless select, and checked as the builtin
checks it. A literal, a bound name, `(+ P 0)`, a helper call and
`(first t)` each give one probability. A column gives one per row and is
the builtin's `type` error, as a vector is; a null, or a value outside
`0..1` (`0..100` for `percentile`), is its `domain` error. None of them
answers the median instead. Over no rows (an empty table, or a `where:`
that keeps none) there is no row for the probability to be wrong about:
the select answers as for a valid probability, `[0Nf]` over an empty
table and under such a `where:` alike, and `by:` gives no groups.

```lisp
(set q (table [s t] (list [0.0 8.0 16.0 24.0] [0.1 0.2 0.3 0.4])))
(select {v: (quantile s (first t)) from: q})                ; v [2.4]
(select {v: (quantile s (first t)) from: q where: (> s 5)}) ; v [11.2]
(select {v: (quantile s t) from: q})      ; error: type
(select {v: (quantile s 1.25) from: q})   ; error: domain
```

Under `by:`, the count of `top` and `bot` and the atom side of `wsum`,
`wavg`, `cov`, `scov` and `pearson_corr` answer the same whether written,
held by a name (a global, a parameter, a `let`) or computed by builtins
that read no column: `(top price n)`, `(top price (+ 1 1))` and
`(top price 2)` give each group's two largest prices, and
`(wsum (at [2] 0) size)` is `(wsum 2 size)`. Such an atom is evaluated once
for the query, so an effect in it runs once. A name holding the count is
checked as the written count is: a float is `type`, `0` is `range`. A
computed count outside `1..1024` keeps its own route: one taken with
`first` or `last`, `(top price (first [0]))`, gives empty groups for `0`, a
null or a negative count and whole groups above 1024, as `top` does outside
a query. A count taken over a column, `(top price (count price))`, is each
group's. The atom side of the binary aggregates computed from a column,
`(wsum (first size) size)`, is a `type` error, and an aggregate of a
literal vector of another length than the table,
`(top price (count [1 2]))`, is its direct call, `2`, as without `by:`.

```lisp
(set n 2)
(select {hi: (top price n) by: sym from: trades})          ; two per group
(select {w: (wavg size (+ 1 1)) by: sym from: trades})     ; as (wavg size 2)
```

A keyless aggregate of two arguments, `cov`, `scov`, `wsum`, `wavg`,
`pearson_corr`, `top`, `bot`, `quantile` or `percentile`, answers the
builtin's value over the rows, whatever else the select asks for. `top`
and `bot` give one cell, the list the builtin returns. Over no rows `cov`,
`scov`, `wavg` and `pearson_corr` give `0Nf`, `wsum` gives `0.0`, and
`top` and `bot` give an empty list:

```lisp
(set w (table [c f v] (list [1 5 3] [1.5 2.0 4.0] [10 20 30])))
(select {k: (top c 2) from: w})                    ; k (list [5 3])
(select {r: (cov c f) from: w where: (> v 99)})    ; r [0Nf]
```

#### A vector literal alone or beside a column

Under a `where:`, a keyless output of arithmetic over a vector literal and
an aggregate that reads no column reads the literal in one of two ways.
Standing alone, the literal is read whole, as in v3.5.0. Beside a column,
it is read as the kept rows, as the column is. The two readings stay as they are
([#2101](https://github.com/RayforceDB/rayforce/issues/2101)):

```lisp
(set t (table [a b] (list [10 20 30] [1 2 3])))
(at (select {r: (+ [1 2 3] (count t)) from: t where: (> a 10)}) 'r)       ; [4 5 6]
(at (select {x: a r: (+ [1 2 3] (count t)) from: t where: (> a 10)}) 'r)  ; [5 6]
(at (select {r: (+ [1 2] (count t)) from: t where: (> a 10)}) 'r)         ; [4 5]
(at (select {x: a r: (+ [1 2] (count t)) from: t where: (> a 10)}) 'r)    ; ragged domain error
```

`(count t)` is `3`, the rows of the table `t` names. Alone, the literal
keeps all its rows: `[1 2 3]` plus `3` is `[4 5 6]`, and `[1 2]` plus `3`
is `[4 5]`. Beside `a`, `[1 2 3]`, as long as the table, is read as its
kept rows `[2 3]`, plus `3`, and `[1 2]`, of another length, is the ragged
`domain` error.

#### An `if` whose arms read no row

Under a keyless `where:`, an output that is itself an `if` reads one of two
sets of rows. It reads **the kept rows** only when every item of this list
holds; the output is then what the select from those rows filtered first
gives. When a condition aggregates a column or a computed value such as
`(til 5)`, the arm taken is the output
whole, at any length, as the direct call on the kept rows gives it, and
over no kept rows it is the direct call on no rows. When no part of the `if` contains
an aggregate, a literal vector arm or a name holding one is whole too, while a
computed vector arm, such as `(til 3)` or `(take V3 3)` taken by
`(if true (til 3) 0)`, is that vector for each kept row, as over the kept
rows selected first:

1. **The output** is the `if` written in the query, or a call of a helper
   whose body's last statement is such an `if` (the helper is inlined). It
   is not an `if` inside another expression, such as
   `(+ (if (== (sum i) 4) V3 0) 1)`, nor one inside `do`.
2. **Each condition** is one value by its text: an atom, a name holding an
   atom, an aggregate such as `sum`, `count` or `max` (of columns or of
   other values), and elementwise or row-wise builtins such as `==`, `+`
   or `not`, `if`, `and`, `or`, `in`, `not-in` and `within` of those. A
   vector in it is the set of `in` or `not-in` or the range of `within`, or
   is under an aggregate. A condition that may give several values, such as
   `(> (til 3) 0)`, reads the rows before the `where:`, its values aligned
   with them: with the arm `[10 20]` it is the `length` error, with
   `[10 20 30]` the cells of the original rows. So `(== (sum i) 4)`,
   `(if (> (sum i) 3) true false)`, `(== (sum (if (> i 1) i 0)) 3)`,
   `(> (sum (in i [1 3 5])) 0)` and `(> (sum W3) 3)` are such conditions.
   So is the one test of an `if` with one or two arms that is a direct
   call of a helper the select runs once as an aggregate comparison,
   though the helper binds a local or has an effect
   ([aggregate helper conditions](#aggregate-helper-conditions)), when
   neither arm calls a helper, has an effect or is an `if`: with `f`
   `(fn [v] (let m (max v)) (> m 3))` over `x` `[1 2 3 4]`,
   `(if (f x) [7 8 9 6] 0)` under `where: (!= x 2)` is `[7 8 9 6]`, the
   helper's effect running once. The kept rows then hold the columns the
   output and the helper's body name.
   A helper whose body calls another helper, a local, or a builtin such as
   `eval` keeps every column of the kept rows instead, as selecting from
   the rows filtered first does: `(fn [v] (f v))` gives the same
   `[7 8 9 6]` at that cost.
   A call's head is the builtin even when the table has a column of that
   name, as the select runs it: over a table with a `sum` or a `count`
   column, `(sum i)` and `(count i)` are still the aggregates, and `(h i)`
   below still gives `[10 20 30]`.
   Under an aggregate a free vector as long as the table, such as `W3`
   here, is read as a column of it, as in
   [aggregate sources](#aggregate-sources)
   ([#2088](https://github.com/RayforceDB/rayforce/issues/2088)): only that
   aggregate reads the kept rows of the vector, so it can choose another
   arm than the direct call, which reads all of it. The arm it chooses is
   still whole. This holds in a helper's `if` too, when the `where:` has no
   effect: `(g i)`, with `g` `(fn [x] (if (== (sum (+ W3 x)) 8) (msum 2 V3) 0))`,
   is `[10 30 50]`, as the `if` written in the query.
3. **Each arm** reads no row: a literal, a name holding a value, an
   aggregate of columns, a builtin of those, or an `if` of the same kind,
   whose arm taken is read so in turn. A running or windowed call such as
   `sums`, `deltas`, `fills`, `msum` or `mavg` is such a builtin when its
   argument reads a column only under an aggregate: `(sums V3)`,
   `(msum 2 V3)` and `(sums (* V3 (count i)))` run over the whole vector,
   the count reading the kept rows; `(sums i)` and `(sums (* V3 i))` read
   rows. An aggregate in an arm of a free vector as long as the table reads
   its kept rows, as in a condition: with `V2` `[10 20]`,
   `(+ V2 (sum W3))` is `[14 24]`, where the select from the rows filtered
   first, which has no `W3` column, reads all of `W3` and gives `[16 26]`.
4. **Each other output** is a column, an atom, a name holding an atom, an
   aggregate, an elementwise builtin of those (an `if` per row included),
   another builtin of a column whose other arguments are each one value,
   such as `(as 'STR k)` or `(reverse i)`, or a helper that inlines to one
   of these. A computed vector beside the rows, such as `(til 2)` or
   `(+ i (til 3))`, is read against the rows before the `where:`, in either
   order, and the `if` reads those rows too: `(+ i (til 3))` stays `[1 5]`,
   the kept rows of `[1 3 5]`.
5. **No name** the `if` reads is another output's name, and the select has no
   `by:`, `take:`, `asc:`, `desc:` or `nearest:`; an `update` is not one.
6. **At most nine `if`s** are nested, each in an arm of the one above it; a
   tenth makes the whole output read the rows before the `where:`. Nor may
   the output nest more than 16 calls deep, the `if` counted: an arm of 15
   nested `neg` calls around `V3` is read over the kept rows, one of 16
   reads the rows before the `where:` and gives `[10 30]`.

A bare vector literal, an `if` with an arm that reads a column, such as
`(if (> (count i) 99) i [1 2])`, and an `if` whose condition reads each row,
such as `(if (> i 1) [10 20 30] 0)`, read **the rows before the `where:`**:
a vector as long as the table is the column the `where:` filters. One of
another length is no column: a bare `[1 2]` is an error (`length`, or
`domain` beside a column), and so is the arm `[1 2]` when the kept rows take
it, while one no row takes plays no part, as in `(if (> i 9) [1 2] 0)`; `[7]`,
of one value, is that value for each row.

Any other `if` outside the list is not promised the kept-rows reading, and
may read the rows before the `where:`, its arm then filtered or an error,
or be read whole by another rule. Such are an `if` whose condition is
`(fold + 0 i)`, `(at i 0)`, `(last (sums i))`, `(> (til 3) 0)` or uses
`map`, `do`, `let` or a nested select written in the condition, or a call
of a helper that tests each row; one with an arm of more than 256 plan nodes
([#3163](https://github.com/RayforceDB/rayforce/issues/3163)); one that names another output, as
`{a: (sum i) r: (if (== a 4) V3 0)}`; one inside `do` or another expression;
and one beside `(sums i)`, `[1 2 3]`, `(at V3 0)`, `(til 2)`,
`(+ i (til 3))`, `(map h1 i)`, `(fold + 0 i)` or `(let z i)`. For those, select from the rows filtered
first.

```lisp
(set T (table [i] (list [1 2 3])))
(set V3 [10 20 30])
(set W3 [1 2 3])
(set h (fn [x] (if (== (sum x) 4) [10 20 30] 0)))
(set g (fn [x] (if (== (sum x) 4) V3 0)))
(h [1 3])                                                          ; [10 20 30]
(at (select {r: (h i) from: T where: (!= i 2)}) 'r)                ; [10 20 30]
(at (select {r: (g i) from: T where: (!= i 2)}) 'r)                ; [10 20 30]
(at (select {r: (if (== (sum i) 4) [10 20 30] 0) from: T where: (!= i 2)}) 'r) ; [10 20 30]
(at (select {r: (if (== (sum i) 4) [10 20] 0) from: T where: (!= i 2)}) 'r)    ; [10 20]
(at (select {r: (if (in (sum i) [4 5]) [10 20] 0) from: T where: (!= i 2)}) 'r) ; [10 20]
(at (select {r: (h i) from: T where: (> i 9)}) 'r)                 ; [0], (h []) is 0
(at (select {r: (if (== (sum i) 4) (sums (* V3 (count i))) 0) from: T where: (!= i 2)}) 'r) ; [20 60 120]
(at (select {r: (if (== (sum i) 4) (msum 2 V3) 0) from: T where: (!= i 2)}) 'r) ; [10 30 50]
(at (select {r: (if (== (sum W3) 4) V3 0) from: T where: (!= i 2)}) 'r)       ; [10 20 30], W3's kept rows sum to 4
(at (select {r: [10 20 30] from: T where: (!= i 2)}) 'r)           ; [10 30], a bare literal
(at (select {r: (if (> i 1) [10 20 30] 0) from: T where: (!= i 2)}) 'r)        ; [0 30], per row
(select {r: (if (> (count i) 99) i [1 2]) from: T where: (> i 1)}) ; error: length, a column arm
```

When the kept rows take an arm of one value and a condition reads a column,
the output is that value, as the helper gives it:
`(if (== (sum i) 99) [10 20 30] 0)` above is `[0]`, and
`(if (> (sum i) 100) 0 (if (== (sum i) 99) BIG 7))` is `[7]`. A
column-free aggregate has the same shape: `(if (< (sum (til 10)) 0)
(til 3))` gives `[0]` even when no rows are kept. Without an aggregate,
a scalar is given for each kept row: `(if false (til 3) 42)` is `[42 42]`.

For the outputs above with **at least one potentially vector-valued arm**,
the conditions are asked once over the kept rows. A skipped call such as
`(msum 2 (til n))` is not built, even on empty input. This guarantee does
not cover scalar-only arms: `(if false (sum (til n)))` may still build
`(til n)`. Outside the list above the previous execution rules also apply
([#3161](https://github.com/RayforceDB/rayforce/issues/3161)).

A helper is read after the `where:` has run: a global the `where:` sets is
read as it left it, as the `if` written in the query and the direct call
read it, and the `where:` runs once. So does the `from:`: an expression
there, a call with an effect or a nested select, is evaluated once.

Beside an output of the kept rows (item 4), such as the column `i` or a
helper of it, `(h1 i)`, in either order, the arm taken stands beside them
when it is as long as they are, and is otherwise an error (`domain`, ragged
columns, or `length`), as in the select from those rows.

Until 2026-12 such an `if` read the rows before the `where:`: the
examples above gave `[10 30]` for the helpers and the written `if`, the arm
`[10 20]` raised `length`, beside the column `i` an arm as long as the
table gave its kept rows, and an arm of one value taken gave it once for
each kept row. An arm of text beside a vector arm, as in
`(if (> (max x) 3) [7 8 9 6] 'z)` or with `"z"`, raised `type` (`if:
branches mix I64 and SYM`); it now gives the arm taken, `[7 8 9 6]` or
`[z]`, as the direct call on the kept rows does. A quoted column name, `'x`,
reads that column, so such an `if` keeps the rows before the `where:`. To
keep that reading, make the vector a column and name it
in the arm, which then reads a row:
`(at (select {r: (if (== (sum i) 4) V 0) from: (update {V: [10 20 30] from: T}) where: (!= i 2)}) 'r)`
is `[10 30]`, and with `'z` for `0` it is the same
([#3154](https://github.com/RayforceDB/rayforce/issues/3154)).

### Queries over no rows

A select over no rows raises the error the same select raises over rows,
when that error follows from the expressions and the types of the columns:
a `type`, `arity`, `name`, `rank` or `nyi` error, with the text a table of
one row gives. No rows means an empty table (a parted table whose
partitions are empty included), or a `where:` that keeps none, keyless or
under `by:`. So does an `update`, with `by:` or without, a `delete`, and
the `count` of a select, over an empty table. A valid query answers as
before.

```lisp
(set t (table [n s g] (list [1 2] ["a" "b"] ['p 'q])))
(set z (take t 0))
(select {r: (+ s 1) from: t by: g})        ; type: cannot add str and i64
(select {r: (+ s 1) from: z by: g})        ; the same error
(select {r: (+ s 1) from: t where: (> n 9)})   ; the same error
(select {r: (foo n) from: z})              ; name: 'foo' undefined
(select {r: (+ n 1) from: z by: g})        ; r is an empty LIST, as before
(select {r: (prior - n) from: z})          ; r is empty, as before
(update {r: (+ s 1) from: z by: g})        ; type: cannot add str and i64
(delete {from: z where: (== (+ n "a") 1)}) ; type, as over t
(count (select {from: z where: (== (upper n) 'a)}))   ; type, as over t
(update {r: (if (> (+ s 1) 0) 1 0) from: z})   ; type, the if's condition
(update {r: (if (> n 0) (+ s 1) 0) from: z})   ; no rows: no arm is run
```

The select is run once more, as it is, over a table of one row: each
column a one-row vector of its type, holding `1`, `1.0`, `true`, the epoch
plus one, a GUID that is not null, or for a text or symbol column the
column's own name, which is a symbol already. A parted table gives one
partition of that row. The run takes the route the select takes over rows,
keyless or under `by:`, and its error is the select's; when it raises, it is
run over two such rows as well, and an error the two rows do not give is not
raised (`(take i i)` under `by:` raises over a group of one row only). The
run adds no symbol: one that would fails it, and the select answers as
before. Under a `where:` that kept none the run leaves the `where:` out, as
it ran over the rows. Nothing is run when every clause is a name, a
constant or a value known to raise nothing over rows. The planner knows
such a value by the builtin each head calls and the kinds of its operands
(numbers, symbols, or dates or times of one type, from columns, literals
and globals): a comparison of two values of one kind, `in` and `not-in` of
a value and a vector of its kind, `not` of a number or a boolean, `+`, `-`,
`*`, `/`, `%`, `div`, `neg` and `abs` of numbers, `count` of a column and
`sum`, `avg`, `min`, `max`, `first`, `last`, `med`, `dev` and `var` of a
numeric column, and an `if` whose first condition is such a boolean and
whose arms and later conditions are each a name, a constant or such a
value. A `where:` is known only when it is such a boolean. A name that an
earlier output or a `by:` key of the query binds is that value, not the
source column, so a value that reads it is run:
`(select {n: (as 'STR n) r: (if (> n 1) 1 0) from: E})` raises `type`, as
over rows. Such a value is left out of the run when other clauses are run;
an `update` writing it into an existing column runs it, as its type may not
fit the column.

An error that needs the rows' values is not raised over no rows, and these
selects are not run again, so they answer as before:
- a `domain`, `length` or `limit` error, such as `(div i 0)`;
- over a `LIST` column, whose empty column says nothing of its cells'
  types, any error but `name` and `arity`;
- a clause with a branch a value chooses (`if`, `and`, `or`, `try`, in the
  clause or in a lambda it calls), or a call of a column's cell; but an
  output that is a call of `if` is run with its first condition, which
  every row runs, and its arms left out, so an error of that condition is
  the query's, as over rows
  ([#2105](https://github.com/RayforceDB/rayforce/issues/2105)), when
  its arms and later conditions, each run alone over the row, raise
  nothing (one that raises sends the rows row by row, and the query
  answers as before) and it is no `update` whose `if` aggregates a column
  and reads one row by row where its first condition alone does not do
  both (its rows may raise `nyi`); the arm a
  condition of one value takes is the query's as
  [control flow](../language/control-flow.md) describes.
  In a lambda the clause calls, named or written in place, an `if` whose
  conditions read no column, local or lambda, such as
  `(if (nil? 1) "a" x)`, takes the branch every row takes, so it is run as
  the rest of the lambda is: a keyless query, or one whose `where:` keeps
  no row, raises over no rows the error its rows raise
  ([#2474](https://github.com/RayforceDB/rayforce/issues/2474)); under
  `by:` the lambda answers as before;
- a clause that reads a value as a key, a name, a type or a pattern: `at`,
  `get`, `value`, `eval`, `resolve`, `parse`, `load`, a dict or list
  applied, a call of a local's value, and `as` or `format` whose type or
  pattern is read from a text column;
- a clause with an effect, which no row runs; keyless or under `by:` alike,
  the select answers an empty column and runs no effect but a leading one
  (a keyless `if` whose conditions are each one value is the exception,
  below);
- a keyless aggregate under a `where:` that keeps none, which answers one
  row of nulls.

A leading effect of a `do`, such as `(do (set n 0) …)`, runs once before the
output, with rows or without, keyless or under `by:`. The error is the one
a row of those values gives, which may not be the one other rows give
first: with a `BOOL` column `b`, `(select {from: z where: (xbar 1 b)})`
raises the `type` error a row of `true` gives, while over rows holding a
`false` the same select raises the `domain` error of its zero bucket.

A keyless `if` whose conditions are each one value for the whole column,
such as `true` or `(> (count i) 99)`, takes one arm for every row. Over no
rows it is evaluated once over the empty columns, as `update` and the
direct call evaluate it, also when an arm is one the planner leaves to the
evaluator: one with an effect, a `raise` or `(at i "zq9")`. The arm it
takes raises its error, or gives its value; an effect in that arm runs
once, and one in the other arm does not run. An arm the planner would
compile, such as `(upper d)`, is not run either when not taken, so
`(if (> (count d) 99) (upper d) 1.5)` is `[1.5]`. A helper the planner
inlines (a pure one-statement lambda) whose body is such an `if`, named
or written in place, answers as its body in place:
`((fn [x] (if (> (count x) 99) (at x "zq9") 1.5)) i)` is `[1.5]`.
The value taken has the shape it has beside a valid arm in its place:
- one row when the `if` reads a column, so `(if (> (count i) 99) (at i "zq9") 1.5)` is `[1.5]`, as `(if (> (count i) 99) i 1.5)` is;
- none when it reads no column, as `(if true 1.5 1.5)`;
- none under a `where:` that kept none of the rows when an arm reads a
  column row by row, as the planner gives such an `if` the kept rows;
  an output of one value beside it, such as `s: (sum i)`, does not make
  that one row.

Before, the select read no row and gave `()`
([#2134](https://github.com/RayforceDB/rayforce/issues/2134)). Three
more spellings of such an `if` answer the same way
([#2198](https://github.com/RayforceDB/rayforce/issues/2198)):
- one call down, as an argument of an elementwise builtin whose other
  arguments have no effect: the call is evaluated once over the empty
  columns and shaped as above, so
  `(+ 1 (if (> (count i) 99) (at i "zq9") 1.5))` is `[2.5]`, as
  `(+ 1 (if (> (count i) 99) i 1.5))` is, and with `i` in place of `1` it is the empty
  column; a call that reads the column whole, such as `count`, answers
  as before;
- without a fallback: the arm taken raises its error, so
  `(if true (at i "zq9"))` raises `type`, as its rows and the direct call
  do; an arm's value, and such an `if` with an effect, answer as before;
- in a helper with an effect in an arm, which the planner does not
  inline, named or written in place, with one statement and a parameter
  for each argument: the helper is called once, as the direct call calls
  it, so `((fn [x] (if (> (count x) 99) (at x "zq9") (do (set n 1) 1.5))) i)`
  is `[1.5]` and its effect runs once. A helper whose condition is read
  row by row still reads no row. A named helper whose body reads a free
  name that is also a column of the table is called once too when its
  condition aggregates its argument, as `(count x)`, and the name reads
  the column, empty here, as such a helper's body reads it over the column
  ([#2335](https://github.com/RayforceDB/rayforce/issues/2335)).

The same holds at any depth: such an `if`, or such a helper, as an
argument of an elementwise builtin that is itself an argument of one,
is evaluated once with the call around it, so
`(+ 1 (neg (if (> (count i) 99) (at i "zq9") 1.5)))` is `[-0.5]`, and
`(+ 1 (H2 i))`, with `H2` set to the helper above,
`(fn [x] (if (> (count x) 99) (at x "zq9") (do (set n 1) 1.5)))`, is
`[2.5]`, its effect run once
([#2242](https://github.com/RayforceDB/rayforce/issues/2242)). An effect in
another argument runs once, as one call down. A call with more than one
such argument answers as before, unless such a helper is one of them: it is
called once and the call around it gives the direct call's value,
`(+ (H2 i) (neg (if (> (count i) 99) (at i "zq9") 1.5)))` being `[0.0]`
([#2335](https://github.com/RayforceDB/rayforce/issues/2335)).

A lone `select` output that is a non-element-wise call the planner leaves to
the evaluator — `within`, `like`, `in`, `nil?`, `as`, `xbar`, or an `if`
whose arms share a type — takes over no rows the type the direct call gives
over the empty columns, which for a count-independent output is the type its
rows give, not the empty `LIST` it gave before
([#2475](https://github.com/RayforceDB/rayforce/issues/2475)). The output is
evaluated once over the empty columns, as the direct call and the lowered
`==` beside it are, and keeps the typed empty vector it yields, so
`(select {r: (nil? (- d1 d2)) from: e})` is an empty `B8` column, as
`(select {r: (== (- d1 d2) 0) from: e})` already was. An `update` output of
one of those builtin calls types the same; an `update`'s `if` over no rows
keeps its empty `LIST`. An output a later output or clause reads keeps its
empty `LIST`, since typing it would change that reader's own run over no
rows; so does an output that reads an earlier output, whose empty `LIST`
stands in for its column; so does one whose arms mix types and raise over
rows, such as `(if b (- d1 d2) sp)`, which the run over the empty columns
cannot type, and one with an effect, which no row runs.

An `update`, a `delete` and the `count` of a select over an empty table
are run once more the same way, over a table of their own: the run writes
no named table, and when it raises, the query raises before it writes. The
rules above hold for each: a query whose clauses are all names or
constants is not run again, and one with an effect, a branch a value
chooses (but the first condition of an output's `if`), a value read as a
key, a name, a type or a pattern, or a `LIST` column (but `name` and
`arity`) answers as before. An `update` evaluates an `if` whose condition
reads the rows row by row, so over no rows it ran nothing: `(update {r: (if
(in (+ 'a 1) s) 1 0) from: z})` now raises the `type` error its rows raise. Under a `where:` that
keeps none of a table's rows, an `update`, a `delete` and the `count` of a
select evaluate their clauses over the rows already, and raise as they do.

### Filter + Group-by

Filter first, then group by. Chain two `select` calls for correct results:

```lisp
; Step 1: filter to Buy rows only
(set buys (select {from: trades where: (== side "Buy")}))

; Step 2: group and aggregate
(select {from: buys by: sym
         buy_qty: (sum qty)})
; sym  buy_qty
; ---  -------
; AAPL     400
; GOOG     125
```

### Sorting with `asc:` and `desc:`

Sort the result by one or more columns. Use `asc:` for ascending and `desc:` for descending order:

```lisp
; Sort by price ascending
(select {from: t asc: price})

; Sort by price descending
(select {from: t desc: price})
```

Sort by multiple columns by passing a symbol vector:

```lisp
; Sort by sym ascending, then price ascending
(select {from: t asc: [sym price]})
```

Mix ascending and descending with separate clauses. Sort priority follows the order of clauses in the dictionary:

```lisp
; Primary: sym ascending. Secondary: price descending.
(select {from: t asc: sym desc: price})
```

A sort key names a column of the result. A key that names an output sorts by
that output's values, computed or renamed, even when a source column has the
same name; the answer is the one `xasc`/`xdesc` gives on the unsorted select. A
source column is used only when no output has the key's name, and it is not
added to the result. That fallback applies to a plain select only: in a select
with `by:`, or one whose outputs are all aggregates, the result rows are groups
(or one row), so a sort key must name an output. A key that names only a
source column there is not supported, e.g. `(select {r: (sum a) from: t by: k
asc: c})`. A key missing from the sortable result raises a `schema` error
that includes the key, for example `sort key 'zz' is not available to this SELECT`:

```lisp
(set t (table [a b] (list [3 1 2] [0 2 1])))
(select {r: (+ a 1) from: t asc: r})   ; r: [2 3 4]
(select {b: a from: t asc: b})         ; the output b: [1 2 3]
(select {c: a from: t asc: b})         ; the source b: c is [3 2 1]
```

With `by:`, `desc: r take: 2` returns the two groups with the largest
values of `r`, even when `r` is computed after grouping, as in
`r: (sum (eval VC))`. With `asc: r`, it returns the two smallest.
The position of `r` among the outputs does not affect the ranking.

The sort is stable: rows that tie on every sort key keep the order in which
they first appear in the source, and in a grouped select the group whose first
source row comes first wins a tie. A `take:` after the sort therefore returns
the same rows on every run, on in-memory, splayed and parted tables alike.

There is one exception for now: when the group keys are integer, temporal or
symbol columns, the order of groups that tie on the sort keys is not
guaranteed, because the engine may emit such groups in key order
([#1678](https://github.com/RayforceDB/rayforce/issues/1678)). If the order of
ties matters, add the group key as a last sort key, as in
`(select {r: (count v) from: t by: k asc: [r k] take: 10})`.

### Limiting Rows with `take:`

Limit the number of rows in the result. Positive values take from the beginning, negative from the end:

```lisp
; First 5 rows
(select {from: t take: 5})

; Last 3 rows
(select {from: t take: -3})
```

For a range slice, pass a two-element vector `[start count]`:

```lisp
; Skip 10 rows, then take 5
(select {from: t take: [10 5]})
```

### Combining Clauses

All clauses can be combined. They apply in this order: `where:` → `by:` / projection → `asc:`/`desc:` → `take:`

```lisp
; Filter, sort, and limit in one query
(select {from: trades where: (> price 100) desc: price take: 10})
; Top 10 most expensive trades above $100
```

## Update

The `update` form modifies columns in-place on a quoted table variable. It supports the same `where:` and `by:` clauses as `select`. Over an empty table it raises the error it raises over rows, as a select does (see [Queries over no rows](#queries-over-no-rows)).

### Column Mutation

Update one or more columns with a new expression. The table is modified in-place when the first argument is a quoted symbol:

```lisp
(set tab (table [sym price volume]
    (list [AAPL GOOG MSFT] [102 203 99] [500 400 900])))

; Increment volume by 1
(update {volume: (+ 1 volume) from: 'tab})
; => tab           (returns the quoted table symbol, not the table)

; The mutation is applied in-place; re-query to see it:
tab
; sym  price volume
; ---  ----- ------
; AAPL   102    501
; GOOG   203    401
; MSFT    99    901
```

An update output named twice is a `domain` error when the table holds no
column of that name, since it would add two columns of one name; when the
table holds the column, the first writes it. A grouped update (`by:`) refuses
any output named twice, ``update: duplicate column name `a` ``, the table's
columns included.

### Conditional Update

Apply updates only to rows matching a predicate:

```lisp
; Apply a custom function to price where volume == 901
(update {price: ((fn [x] (+ x 11)) price) from: 'tab where: (== volume 901)})
; sym  price volume
; ---  ----- ------
; AAPL   102    501
; GOOG   203    401
; MSFT   110    901
```

In an `update` with `by:`, the result of a row-dependent `if` has one value
per row of the group, also when a helper contains the `if`. Arithmetic
between it and a vector that is the same for every row raises `length` when
the two lengths differ, as the direct call does. An atom, a vector of one
element and a vector as long as the group are accepted. A cast of such a
vector, a table's column or a dict's value (`(as 'I64 M)`, `(at t 'x)`) is
read the same way, and so is a column in the arithmetic around the `if`:
`(+ (g v) (+ v M))` raises too. Each group below has two rows, and `M` has
four values:

```lisp
(set M [4 5 6 7])
(set u4 (table [v k] (list [1 2 3 4] [0 1 0 1])))
(set g (fn [x] (if (> x 1) (+ x x) x)))
(update {r: (+ (g v) M) from: u4 by: k})  ; length (2 and 4)
```

Earlier versions gave one vector per row. To keep that result, use `map`:

```lisp
(at (update {r: (map (fn [x] (+ (g x) M)) v) from: u4 by: k}) 'r)
; ([5 6 7 8] [8 9 10 11] [10 11 12 13] [12 13 14 15])
```

A vector held in a row's own cell of a list column belongs to that row: the
arithmetic reads it whole, whatever its length. A row for which the `if`
gives an atom instead stands for the group: with a list column `w`,
`(+ (if (> v 1) w 0) M)` raises when a row takes the `0`. Write
`(map (fn [x c] (+ (if (> x 1) c 0) M)) v w)` to keep a list per row.

The error is raised only when a row reaches the addition. An effect written
later in the query, such as `(do (set C 1) 1)`, does not run then, unless the
addition reads a name it writes or code the query cannot read ahead, such as
`eval`, comes after it.

Comparisons, such as `(> (g v) M)`, and a vector taken out of a list, such as
`(first (list M))`, still give one vector per row.

Set a column to a constant for matching rows:

```lisp
(update {price: 0 from: 'tab where: (== volume 901)})
```

If an update calls a closure that captured a native function supplied by
an embedder, the native can read any column of the matching rows through
`ray_env_get`. A column takes precedence over a global of the same name,
even after the global that held the native is rebound. When only some rows
match, this can require gathering every column, including strings and lists,
even if the native only uses its argument.

An aggregate in an update with `where:` is computed over the rows the
`where:` keeps, as in a `select` with the same `where:`, whether it stands
alone, inside a larger expression or inside a helper. Running functions
(`sums`, `deltas`, `prior` and the rest) run over the whole table, as in
[Running functions under `where:`](#running-functions-under-where), and the
kept rows take their values. Rows the `where:` drops keep their old value
(a new column is null there):

```lisp
(set r (table [name room score] (list ['Ann 'Bob 'Cid 'Dan] ['A 'B 'A 'B] [60 20 45 35])))
(update {s: (max score) from: r where: (== room 'A)})               ; s: [60 0Nl 60 0Nl]
(update {s: (- score (avg score)) from: r where: (== room 'A)})     ; s: [7.5 0Nf -7.5 0Nf]
(update {s: (sums score) from: r where: (== room 'A)})              ; s: [60 0Nl 125 0Nl]
(update {s: (- (sums score) (max score)) from: r where: (== room 'A)}) ; s: [0 0Nl 65 0Nl]
```

The named (`from: 'r`, in place) and value (`from: r`) spellings give the
same values.

A vector as long as the table beside such an aggregate, written in place or
bound to a name (a global, or a `let` or a parameter of the function the
update runs in), read elementwise or as an arm of an `if` whose two arms'
values have one type, is read as the kept rows, as in a `select` with the
same `where:` and as the update reads it without the aggregate: over `t`
with `a` `[10 20 30]` and `where: (> a 10)`,
`(update {r: (+ [100 200 300] (count a)) from: t where: (> a 10)})` gives
`r` `[0Nl 202 302]`. Before, it was the `length` error
([#2100](https://github.com/RayforceDB/rayforce/issues/2100)). A pure
helper whose body is that expression answers the same, since the planner
writes it in place; a helper the planner does not write in place keeps the
`length` error, such as a closure that reads such a vector itself or a
helper that calls itself. Beside a closure's call, `(+ [100 200 300] (c a))`,
the vector is read as beside any other.

An arm has a type when it is written (a vector, a name, a literal atom, a
column), or when it is a call the `select`'s `if` reads row by row: a call
of a builtin whose function carries the elementwise flag (`RAY_FN_ATOMIC`:
`+`, `-`, `*`, `/`, `%`, `div`, `pow`, the comparisons `>`, `<`, `>=`,
`<=`, `==`, `!=`, and `neg`, `abs`, `round`, `floor`, `ceil`, `sqrt`,
`log`, `exp`, `fill`) over such operands, which the plan holds and which
runs without an error, as `(if c v (* v 2))`. A call of any other builtin
has no type: `not` carries no such flag, so `(if c b (not b))` keeps the
error. An arm that calls a helper is the body the planner writes in its
place: with `h` bound to `(fn [x] (* x 2))`, a pure one-statement helper,
`(if c v (h v))` answers as `(if c v (* v 2))`, while a helper with
statements before its value, written as a `do`, and a closure, which the
planner does not write in place, keep the error.

These still raise `length`: an expression with an effect left once its
helpers are written in place, such as a call of a helper whose value sets a
name, so no effect runs twice (a helper's statements before its value run
once and do not count); one that reads more than fifteen such vectors, or
whose calls nest more than sixteen deep; an `if` whose arms' values have
two types, which the `select`'s `if` refuses or widens, or whose arm the
`select` reads whole (a `reverse`, a cast, a helper
other than a pure one-statement one, a `raise`, an arm the
plan declines such as a `DATE` vector plus a number), inside whose arms no
vector is read as the kept rows; and a vector a closure captures, which the
update does not see.

### Column types

An updated column keeps its type, with or without `where:` and `by:`. A value of the column's type is stored as it is. A value of a type that widens into it without loss is stored at the column's type:

- `BOOL` and `U8` widen into any wider integer or float;
- `I16` widens into `I32`, `I64`, `F32` or `F64`;
- `I32` widens into `I64` or `F64`;
- `I64` widens into `F64`;
- `F32` widens into `F64`.

So `(update {v: 7 from: t by: k})` over an `F64` column `v` gives `7.0` in every row. Any other type is a `type` error: an `F64` value into an `I64` column, an `I64` value into an `I32` column, or an integer into a `DATE` column. Cast explicitly to store it, for example `(update {salary: (as 'I64 (* salary 1.1)) from: 't})`.

Integer arithmetic yields `I64`, so to update an `I32`, `I16` or `U8` column, write the literal in the column's type, as in `(update {qty: (+ qty 1i) from: 't})`, or cast the result.

A `LIST` value into a typed column is a `type` error, except that under `where:` a `LIST` of temporal atoms of two types that mix, as `min` or `max` of two temporal types answers, is judged by the kept rows (see [Result types](../language/math.md#result-types)). A `LIST` column keeps its type too: a `LIST` value is stored as it is, and an atom or a typed vector is boxed into it cell by cell, so `(update {l: [1 2 3] from: t})` gives a `LIST` of three `i64` atoms. The same holds with `where:` and `by:`: under `where:` the kept rows take their cell of the value (an atom is boxed into each) and the others keep theirs, so `(update {l: 7 from: t where: (== k 1)})` boxes `7` into the rows of `k` 1; under `by:` each group's result is boxed into its rows, whatever its type. `first` or `last` of a `LIST` column is one cell for the group (or for the rows), as in a select, so every row of the group holds that cell, a vector included: with `U: (table [g l] (list ['a 'a 'b] (list [1 2] [3] [4])))`, `(update {l: (first l) from: U by: g})` gives `(list [1 2] [1 2] [4])`; a `where:` that keeps no row leaves the column as it is. A row-wise value, such as `(at l i)` with `i` a column, gives each row its own cell, its index counting within the group under `by:`. `(at l 0)`, a `LIST` column at a one-value index, is one cell of the group (under `by:`) or of the kept rows, as `first` is, held by every one of those rows. A new column under `where:` from `first` or `last` of a `LIST` column is a `type` error (a new column under `where:` must be a typed vector), whatever the cell's length: `(update {w: (last l) from: U where: (== g 'b)})` raises it even when the cell is `[4]`. A cell that is an atom is a value of its own type and fills the kept rows as any atom does. A new column takes the value's type. Under `by:`, a new column that a group fills with a `LIST` is a `LIST`, as each group's direct call answers: every group's result is boxed into its rows, a typed one's cells included, so with `t: (table [k v l] (list ['a 'a 'b] [1 2 3] (list [1 2] "two" 'three)))`, `(update {p: (if (== (first k) 'a) (reverse v) (reverse l)) from: t by: k})` gives `(list 2 1 'three)`. It stays a `LIST` when every cell has one type, as without `by:`. A `LIST` of one cell is that cell on every row of its group, as a typed result of one value is; a `LIST` of another length than the group is the `length` error.

### Update with Group-by

Combine `where:` and `by:` for grouped conditional updates:

```lisp
(update {price: 0 from: 'tab where: (> volume 400)})
```

## Insert

The `insert` function appends rows to a table. It accepts rows as a list of atoms, a list of vectors, a dictionary, or another table. Column order is flexible — missing columns receive null values.

### Insert from List

```lisp
(set t (table [ID Name Value]
    (list [1 2 3] ['Alice 'Bob 'Charlie] [10.0 20.0 30.0])))

; Insert a single record
(set t (insert t (list 4 'David 40.0)))

; Insert multiple records (list of vectors)
(set t (insert t (list [5 6] ['Eve 'Frank] [50.0 60.0])))
```

### Insert from Dictionary

Dictionaries allow columns in any order. Missing columns are filled with null:

```lisp
; Columns in different order
(set t (insert t (dict [Value Name ID] (list 120.0 'Leo 12))))

; Partial columns — Value will be null
(set t (insert t (dict [ID Name] (list 14 'Nancy))))
```

### Insert from Table

```lisp
; Append another table (column order can differ)
(set t (insert t (table [Value ID Name]
    (list [180.0 190.0] [18 19] ['Rose 'Sam]))))
```

### In-place Insert

Pass a quoted table symbol for in-place mutation:

```lisp
; Mutate table in-place (no set needed)
(insert 't (dict [Value Name ID] (list 200.0 'Tom 20)))
```

An in-place `insert`, `upsert` or `delete` that raises an error, `oom`
included, leaves the table as it was: no row is appended, written or
removed, each column keeps its index and attributes, and the name is not
rebound. A column whose string pool the write replaced (one another
column shared) gets its old pool back, so an index it shares with
another column stays on it too. A string the write added to a column's
own string pool stays there unused, and a hash index's slot table it
grew stays grown (a larger `capacity` in `.idx.info`); the values, and
every lookup through the index, are as before. One that answers has written the table
exactly once; a hash index on a column it only appended to is extended
over the new rows.

## Upsert

The `upsert` function inserts new rows or updates existing ones based on a composite key formed from the table's leading columns. The second argument is the **key count** — the number of leading columns used as the match key. It must be in the range `1..ncols`; a count outside it (`0`, a negative count, or more than the table's columns) is a `domain` error. The key may also be a column-name symbol, `(upsert t 'Name row)`, which matches on that one column.

### Insert New Rows

```lisp
(set t (table [ID Name Value]
    (list [1 2 3] ['Alice 'Bob 'Charlie] [10.0 20.0 30.0])))

; Upsert on the first 1 column (ID) as key. ID=4 is new, so insert.
(set t (upsert t 1 (list 4 'David 40.0)))
```

### Update Existing Rows

```lisp
; ID=2 exists — update in place
(set t (upsert t 1 (list 2 'Bobby 25.0)))
; ID Name    Value
; -- ----    -----
;  1 Alice    10.0
;  2 Bobby    25.0  ← updated
;  3 Charlie  30.0
;  4 David    40.0
```

### Upsert from Dictionary

Like `insert`, columns can be in any order:

```lisp
; Columns reordered — upsert matches on ID
(set t (upsert t 1 (dict [Name Value ID] (list 'Bobby2 22.0 2))))

; Mixed insert + update in one call
(set t (upsert t 1 (dict [Value ID Name]
    (list [35.0 140.0] [3 14] ['Charlie2 'Nancy]))))
```

### In-place Upsert

```lisp
(upsert 't 1 (dict [Value Name ID] (list 170.0 'Quinn 17)))
```

### Key Matching

A key matches by value, and **a null key matches a null key** for every key type (integers, floats, temporals, `SYM`, `STR`, `GUID`), in memory and splayed, for single and compound keys. Upserting a null key twice therefore appends one row and then updates it. For `F32` and `F64` keys only the null matches the null; other values compare by value.

```lisp
(set t (table [d v] (list (as 'DATE [2024.01.01 0Nd]) [1 2])))
(upsert 't 1 (list 0Nd 9))
(at t 'v)                          ; [1 9] — the null-keyed row is updated
```

A key value that does not fit the key column is a `domain` error and nothing is written, rather than being narrowed into a duplicate key:

```lisp
(set t (table [k v] (list (as 'I16 [1 2]) [1 2])))
(upsert 't 1 (list 65537 9))       ; error: domain
(upsert 't 1 (list [3 65537] [8 9])) ; error: domain — the 3 is not written either
```

See [Query Operations](../language/functions.md#query-operations) for the full list of key types.

## Delete Rows

`(delete {from: 't where: p})` removes the rows `p` matches; over an empty
table it raises the error its `where:` raises over rows (see [Queries over
no rows](#queries-over-no-rows)). To keep a table's rows by the inverse
condition instead, use `select`:

```lisp
(set t (table [x y] (list [1 2 3 4] [A B C D])))

; Remove rows where x > 2 by keeping rows where x <= 2
(set t (select {from: t where: (<= x 2)}))
; x y
; - -
; 1 A
; 2 B
```

## Quick Reference

| Form | Syntax | Description |
|---|---|---|
| `select` | `(select {from: t col: expr where: pred by: key asc: col desc: col take: n})` | Query table with optional filter, projection, grouping, and aggregation |
| `update` | `(update {col: expr from: 't where: pred})` | Add or modify columns: `{from: 't …}` updates the named table in place, `{from: t …}` returns a new table |
| `insert` | `(insert t rows)` or `(insert 't rows)` | Append rows, or grow a parted table's in-memory live tail with an explicit partition key |
| `upsert` | `(upsert t key-idx rows)` | Insert or update flat-table rows by key match (target, key, row); a null key matches a null-keyed row for every key type, and a key value the key column cannot hold is a `domain` error |
| *delete rows* | `(select {from: t where: (not pred)})` | Remove matching rows via inverse filter |

!!! note "Execution model"
    Supported `select` and `update` expression shapes compile to a lazy DAG. The optimizer applies predicate pushdown, filter reordering, operator fusion, and dead-code elimination before the fused morsel-driven executor processes data in 1024-element chunks. Other expression shapes can use language-evaluator fallbacks to preserve their semantics; not every expression is fused.
