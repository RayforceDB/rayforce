# Control Flow & Error Handling

Conditionals, variable binding, lambdas, error handling, null semantics, and higher-order functions in Rayfall.

## Conditionals: if

The `if` special form evaluates a condition and returns the corresponding branch:

```lisp
‣ (if (> 5 0) "positive" "non-positive")
"positive"
```

Without an else branch, `if` returns `0`:

```lisp
‣ (if 0 "yes")
0
```

More condition/result pairs chain: conditions are tested in order, the
result paired with the first truthy one is evaluated, and an odd trailing
argument is the fallback. Conditions after the first truthy one, and every
other result, are never evaluated:

```lisp
‣ (set classify (fn [x] (if (> x 100) "high" (> x 50) "mid" "low")))
‣ (classify 60)
"mid"
‣ (if false 1 false 2)
0
```

Inside a query (a projection, `where:`, a `by:` key), a chain with a fallback is evaluated row by row like the three-argument form; a chain without a fallback is left to the evaluator. This holds wherever the `if` sits in the expression: in an argument of a builtin call (`(== a (if c 'x 'y))`, `(not ...)`), of `and` and `or`, of `do`, in the value of a `let`, in the expression of a `try`, and in the body of a helper the planner inlines (a pure one-statement lambda). So `(and (> p 0) (== a (if c 'x 'y)))` compares each row with its own arm. These forms keep their own rules: `and` and `or` stop on a scalar that decides them, `do` evaluates in turn, and `try` hands an error raised anywhere in its expression, a mix of arm types included, to its handler for the whole column. Arguments are evaluated left to right, as outside a query, so a `let` in one binds for the arguments after it only: `(== a (let a (if c 'x 'y)))` compares the column with the new value, and `(== (let a (if c 'x 'y)) a)` compares the new value with itself.

In `select` and `update`, the same vector length checks apply to every per-row `if`, however many `if`s the expression holds, however deep they nest and however many pairs a chain has, with or without a fallback; to keep a list per row, write the arm as `(list 1 2)`. A chain without a fallback of 32 or more pairs whose arms have no common type, such as `['x 'y]` beside `0`, raises `type`; a shorter one raises `length`, as before. A per-row pass that runs out of thread stack raises `limit` ([#3478](https://github.com/RayforceDB/rayforce/issues/3478)).

An arm written as a vector, a literal such as `[1 2]` or a name holding a typed vector, whose length is neither one nor the rows' has no value for some rows. When a row takes it, the `if` raises `length`, on every route: `(select {n: (if (> v 1) [1 2] 0) from: T})` over a five-row `T` raises, and a `try` around the `if` gives its handler's value to every row. The error comes from the values the rows already computed, so nothing in the expression runs twice; like any error it stops the query, and an output after it is not evaluated. Only when a `try` in the expression is around such an `if` is the expression around that `if` evaluated a second time, with the `if` raising for every row, so that the `try` answers every row: a side effect there (a helper that counts its calls, a `println`) runs twice for those rows. When the arms also have no common column type, such as `['x 'y]` beside `0`, the `if` raises the `type` error the planner raises for those arms before it reads a row, on every route; an error the expression around the `if` raises first, such as `+` on a symbol, is still that error. An arm no row takes plays no part, so `(if (> v 100) [1 2] 0)` over the same table is five zeros; over no rows it is the empty column; the rows that reach an `if` in another `if`'s arm, and the rows a select's `where:` keeps, are the ones that count. A `take:` does not narrow them: the `if` is read over every row before the take, as an `update` with `where:` reads the expression over every row of the table, so `(select {n: (if (> v 3) [1 2] 0) from: T take: 3})` raises though none of the three rows it keeps takes the arm. A `by:` output, and an `update` with `by:`, reads such an arm against each group's rows. In an `update`, an arm that reads such a vector through elementwise builtins, as `(+ v N)` does or a `do` whose value does, counts the same, and so does a first condition that reads one, as `(> (+ v N) 1)` in a helper inlined over `(+ v N)`, which every row that runs the `if` runs. The error is the one that read raises over the rows, as each group's direct call raises it: over a two-row group and a four-value `N`, `length "expr eval: binary op operand lengths must match, got 2 and 4"`, however deeply helpers nest the read, also where the plan stops at its node limit first ([#2729](https://github.com/RayforceDB/rayforce/issues/2729)). Before, row by row each cell read the whole vector, and the column became a list per row, or a different error depending on the nesting depth. To keep a list per row, say so: `(map (fn [x] (g (+ x N))) v)` in place of `(g (+ v N))`. An arm that puts the vector in a list, `(list v N)`, is a value per row as before. A condition that is a single value takes one arm for every row, and the `if` is that arm whatever its length: `(if true [1 2] 0)` is the projection `[1 2]`, which, as any standalone collection projection, may change the row count ([#1991](https://github.com/RayforceDB/rayforce/issues/1991)). The arm such a condition does not take plays no part either: when the arm taken is a column of the `if`'s type it is the answer and the other arm is not run, and otherwise an error in the other arm, such as `+` on a string, does not stop the query, the taken arm standing in its place, so `(select {n: (if (> (count v) 99) (+ v "a") v) from: T})` is `v`, as the `if` gives outside a query; a taken arm of one value, such as `1.5` or `(sum v)`, is then spread over the rows, or the rows a `where:` keeps (none when it keeps none), as beside a valid arm in its place; over a table with no rows it is the one value, `[1.5]`, as beside a valid empty column. A taken arm of one value beside an arm not taken built only from literals, globals and elementwise builtins over them, such as `[10 20 30]`, a name holding a vector or `(+ [10 20 30] 1)`, written in the query or in a helper, is that one value whatever the vector's length: over two rows without a `where:`, `(if (== (sum i) 99) [10 20 30] 0)` is `[0]`, as with `10` in place of the vector, spread over the rows beside a column and one row beside an aggregate; under a `where:` it is still `[0]` standing alone and is on each kept row beside a column. Before, the vector's length set the number of results. An arm of more than 256 plan nodes, such as `[10 20 30]` inside 128 nested `(+ 1 ...)` calls, is not read through and keeps the old shape everywhere: `[0 0 0]` standing alone, the ragged error beside a column and the `length` error under a `where:`. An arm with a reduction in it, such as `(+ (sum [1 2]) [1 2 3])`, is not covered by the rule either, but its shape depends on where it is written: standing alone without a `where:` it is still `[0 0 0]` and in `update` still the `length` error, wherever it is written; written in the query, beside a column it is now the one value on each row, `[0 0]`, and under a `where:` `[0]`, where both were errors; in a helper (named, a lambda written in place or one of no parameter) it still raises beside a column without a `where:`, the ragged error ([#3163](https://github.com/RayforceDB/rayforce/issues/3163)). Under a keyless `where:`, an `if` whose conditions are one value and whose arms read no row, written in the query or in a helper, is read over the kept rows: its arm taken is the output whole, at any length, as the direct call on those rows gives it, so `(if (== (sum i) 4) [10 20 30] 0)` under a `where:` keeping rows that sum to 4 is `[10 20 30]`, and the arm with a reduction above is `[0]` standing alone; arms of no common type, such as `[7 8 9 6]` beside `'z`, raise no `type` error there, as in the direct call ([An `if` whose arms read no row](../queries/select.md#an-if-whose-arms-read-no-row), [#3154](https://github.com/RayforceDB/rayforce/issues/3154)). An arm the planner leaves to the evaluator, one with an effect, a `raise` or `(at i "zq9")`, answers the same over a table with no rows: the select evaluates the `if` once over the empty columns, as `update` and the direct call do, so it gives the taken arm's error (its `type` error included) or its value shaped as beside a valid arm, `[1.5]`, an effect in the taken arm running once ([#2134](https://github.com/RayforceDB/rayforce/issues/2134); see [Queries over no rows](../queries/select.md#queries-over-no-rows)); so does such an `if` as an argument of an elementwise builtin, `(+ 1 (if (> (count i) 99) (at i "zq9") 1.5))` being `[2.5]`, one without a fallback whose taken arm raises, and a helper with an effect in an arm, called once as the direct call calls it ([#2198](https://github.com/RayforceDB/rayforce/issues/2198)), and so at any depth, `(+ 1 (neg (if (> (count i) 99) (at i "zq9") 1.5)))` being `[-0.5]` ([#2242](https://github.com/RayforceDB/rayforce/issues/2242)). When the taken arm raises, its error is the query's and the other arm is not run, so with both arms raising the error is the taken arm's, as outside a query. In a `select` without `by:`, an aggregate that raises in the arm a condition of aggregates does not take raises nothing: `(select {r: (if (> (sum i) 5) i (sum s)) from: T})` over a symbol column `s` is `i`, as outside a query, alone, inside an elementwise builtin such as `(+ 1 (if ...))` and along a chain of such conditions. The taken arm must be read elementwise: columns, atoms, aggregates and elementwise builtins over them; any other arm, such as `(reverse i)` or `[1 2]`, an `if` with an effect, and a select over no rows raise the error as before ([#2179](https://github.com/RayforceDB/rayforce/issues/2179)). Its length plays no part either: a taken column of any length is the answer (an empty one is the empty column, over no rows too), and `update` evaluates an `if` whose conditions are all one value over the whole columns and gives the select's answer or error, never `nyi`, for such an `if`, however a condition is written (`'q` or `(quote q)`), including `not` or a cast of one value and a lambda called in place, with arguments of one value or with none, `((fn [] (== (first y) 'q)))` ([#2126](https://github.com/RayforceDB/rayforce/issues/2126)). In a select too, a condition that is a lambda call, written in place or named, with or without parameters, is that one value, as the condition written in place is ([#2142](https://github.com/RayforceDB/rayforce/issues/2142)). A builtin that reads the whole column, or gives a whole value, beside such an `if` or in the arm it takes is read over the whole columns, in a select as in `update` and the direct call: `(if (> (count i) 2) (til 4) i)` is `[0 1 2 3]`, `(+ (if true 1 0) (reverse i))` is the direct call's `[2 5 2 4]`, and `(+ (if true 1 0) (prior - i))` is `[1 -1 4 -2]` ([#2131](https://github.com/RayforceDB/rayforce/issues/2131)). So it is when such an `if` sits in another call there, at any depth, as in a `let`, a call of `neg` or a helper: `(+ (neg (if true 1 0)) (reverse i))` is `[0 3 0 2]` and `(+ (neg (if true 1 0)) (til 4))` is `[-1 0 1 2]` ([#2208](https://github.com/RayforceDB/rayforce/issues/2208)). An expression with an effect is read over the whole columns too, and its effect runs once, as in the direct call and `update`: a value of the rows' length is the answer, one value is spread over the rows, and a value of another length raises `length`, as in `update`, when the arm taken, or the expression around it, reads a column, so `(if (> (count i) 0) (do (set n (+ n 1)) (distinct i)) 0)` raises with its effect run once ([#2152](https://github.com/RayforceDB/rayforce/issues/2152)); when neither reads one, as in `(if true (do (set n (+ n 1)) (til 2)) i)`, every row gets that value, as row by row. So is such an `if` as an aggregate's argument in a `select`, as in `update`: over `v` `[1 2 3 4]`, `(sum (if (> (sum v) 5) (do (set n (+ n 1)) 2) v))` is `[8]`, the arm taken run once and its one value standing for every row, an arm not taken not read, where row by row the condition saw one row and gave `[10]`; a condition that reads a row column keeps the row-by-row reading ([#2265](https://github.com/RayforceDB/rayforce/issues/2265)). Beside an output read row by row, such as `(+ v 1)`, that one value stands on every row, `[8 8 8 8]` as in `update`, where the select gave the taken arm's own aggregate, `(sum 2)`, on every row, `[2 2 2 2]` ([#2512](https://github.com/RayforceDB/rayforce/issues/2512)). Without an effect, a select still reads such an expression row by row when its value over the whole columns has another length than the rows', such as `(if true (til 2) i)`. A taken arm that reads the whole column or gives a whole value, `distinct`, `reverse`, `asc`, `desc`, `iasc`, `idesc`, `where` or a `concat` of collections, by any name that holds it, is the exception: in a `select` without `by:`, an `if` with no effect anywhere in the output and whose conditions read no row is that arm, read as the arm alone is. An effect, in a condition or an arm, keeps the reading row by row, with the effect run as often as before. So `(if (> (sum i) 5) (distinct [7 7]) i)` is `[7]` once, the direct call's value, where it gave a copy of `[7]` per row, and beside another output it raises the `length` error that arm alone raises ([#2522](https://github.com/RayforceDB/rayforce/issues/2522)). A string in an arm is a string whatever symbols happen to be interned: only a comparison with a symbol reads it as the symbol it spells ([#2085](https://github.com/RayforceDB/rayforce/issues/2085)). Arithmetic on a symbol, a column or a literal, in an arm is the builtin's `type` error when a row takes the arm, never a number made from the symbols' ids, and an arm no row takes raises nothing ([#2110](https://github.com/RayforceDB/rayforce/issues/2110)).

Over no rows no arm is run, but every row runs an `if`'s first condition, so its error is raised as over rows, by a select and an update alike ([#2105](https://github.com/RayforceDB/rayforce/issues/2105)). This holds when the arms and later conditions raise nothing over a row of the columns' types. When one of them raises there, the rows are evaluated row by row, and the query over no rows answers as before. An `update` whose `if` aggregates a column and reads one row by row, where its first condition alone does not do both, also answers as before: its rows may refuse it with `nyi`.

A `where:` predicate or a `by:` output that the planner leaves to the evaluator chooses per row as well, because the evaluator's `if` chooses per row for a boolean-vector condition (below). That covers a side effect in the expression (a lambda that sets a global, `set`, a `try` handler that raises), an `if` inside a helper the planner does not inline (several statements, a closure, recursion), a nested query in an arm or beside the `if` such as `(== a (if c (first (at (select {k: k from: U}) 'k)) 'y))`, and a `by:` output where a `let` in one aggregate's argument binds a name the rest of the output also reads: that output is evaluated per group as written, and each group's `if` chooses per row within the group. A side effect in an arm runs once per evaluation, whatever the condition holds, since both arms are evaluated (but see the second evaluation under a `try` above).

An `update` that writes an existing column over a table with no rows, with an `if` the evaluator runs row by row (a condition that gives a vector for each row, such as `(if (not s) 1 0)` over a symbol column `s`), answers as it does over rows: no row gives a value, so the column keeps its type and holds no row ([#2141](https://github.com/RayforceDB/rayforce/issues/2141)).

The error each row would raise comes first, as for any query over no rows ([#2052](https://github.com/RayforceDB/rayforce/issues/2052)): the first condition, which every row evaluates, is run over one row of the column types, so `(if (distinct i) 1 0)` or `(if (drop 1 i) 1 0)` over an integer column, or a condition calling an unbound name, raises the rows' error with their text.

- Over a column of lists the row holds no list of the rows' type, so only a name or an arity error counts there: `(if (reverse l) 1 0)` over no rows is the empty column, as over rows.
- An error the row raises that the types do not make, such as `(til (- i 2))` refusing a negative count, is not the rows' and is dropped, and a `try` later in the statement catches its own error.
- A condition that sets a value, reads a value as a key or chooses by a value, such as `(at d s)` with `d` a dictionary, or a nested `if`, `and` or `or`, is not run, and the update raises its `type` error for the empty list, as before ([#2164](https://github.com/RayforceDB/rayforce/issues/2164)).

Then the arms are typed, as the planned `if` types them before it reads a row, so over no rows every arm counts, not only the arms rows would take: arms whose types mix raise the `if`'s `type` error, and an arm of a type the column does not take raises the `type` error rows taking it raise, such as `1.5` beside `0` into an integer column, `0` beside `true` into a boolean column (which over rows that all take `true` gives the column of `true`), or a null of another type, `0Nl` into a date column.

- An arm that reads a column, such as `f` or `(+ f 1)`, has a type only a row tells, so it is not checked, and over no rows the column is empty where rows taking it raise; so it is for a later condition in a chain, which a row reaches only by its values. Over rows these raise only where a row's values reach them: `(if (> (asc i) 99) f 0)` is `[0 0 0]` and `(if (> i 0) 1 (distinct i) 2 0)` is `[1 1 1]` ([#2164](https://github.com/RayforceDB/rayforce/issues/2164)).
- When an arm reads no column and has no type the planner gives before a row, such as `(list)`, the update raises its `type` error for the empty list, as before.

An `if` without a fallback, `(if (not s) 1)` or a chain ending in an arm, gives no row's value over no rows either, so the column keeps its type and holds no row ([#2164](https://github.com/RayforceDB/rayforce/issues/2164)). This holds when each of its conditions reads a column and is known to give each row one atom: a column of atoms, or `not`, `nil?`, arithmetic or a comparison over columns and atoms. The rows' values then choose which arm a row stores, or the integer `0` of a row that takes none, so over rows `(if (> i 99) 'a)` into an integer column is `[0 0 0]` and `(if (> i 1) 'a)` into a symbol column raises for the row that takes no arm. The column must take that `0` or an arm known to be an atom: `(if (> i 1) 1 (> i 0) 0)` into a symbol column raises `type`, as every row does. An `if` with any other condition keeps its error, as before: one value for every row (`true`, `(list 1)`; with `true` last, as in `(if (> i 1) 'a true 'b)`, every row takes an arm and none stores the `0`), a comparison with a vector, which every row refuses, and a list or another builtin's call, such as `(concat i 1)` or `(in i [1 2])`, though rows may answer there.

An empty list that reads no column, `(update {i: (list) from: E})` or `()`, is the `length` error it is over rows, under `where:` too; a new column over no rows is the empty list, as before.

A name a `let` in an earlier form of a `do` binds is seen by its last form: `(select {from: T where: (do (let k (if (== act 'New) 'x 'y)) (== a k))})` keeps the rows whose `a` equals that row's arm, since the earlier forms run once over the rows first ([#1612](https://github.com/RayforceDB/rayforce/issues/1612); see [`do` inside a query](#do-inside-a-query)).

### A boolean vector as the condition

When the condition is a boolean vector, `if` chooses per row, outside a query as inside one. Both arms are evaluated, because every row needs one of them; each arm is a vector of the condition's length or an atom that broadcasts:

```lisp
‣ (if [true false true] [1 2 3] [10 20 30])
[1 20 3]
‣ (if [true false] "x" "y")
["x" "y"]
‣ (if (> [3 8 5] 4) 1 0)
[0 1 1]
```

Both arms are always evaluated, whatever the condition holds, so their side effects happen and an arm that raises raises: `(if (< v 100) v (raise 7))` raises as soon as `v` is a vector, even if no cell is `>= 100`. A boolean vector of length one gives a vector of length one, not an atom: `(if [true] 1 2)` is `[1]`. An empty one gives an empty vector.

A query does not run its `if` this way. An arm that no row takes is not evaluated, so an error in that arm does not stop the query. When a row takes the arm, the query raises the same error the direct call raises. The rows that count are those the query reads: every row of the table, or the rows a select's `where:` keeps. Arithmetic on a function is one example, as arithmetic on a symbol is ([#2110](https://github.com/RayforceDB/rayforce/issues/2110)). Take `q` as `(fn [k x] (if (> k 9) (+ x +) x))` and `T` as a table with `k` `[1 2 3 4]` and `x` `[5 6 7 8]`. The direct call `(q [1 2 3 4] [5 6 7 8])` evaluates `(+ x +)` and raises `type`, though no cell of `k` is over 9. `(select {r: (q k x) from: T})` and `(update {r: (q k x) from: T})` both give `[5 6 7 8]`. With the condition `(> k 2)`, the select and the update raise `type`, because rows 3 and 4 take the arm. `(select {r: (q k x) from: T where: (< k 3)})` gives `[5 6]`, because neither row it keeps takes the arm. The direct call over those two rows, `(q [1 2] [5 6])`, still raises ([#2337](https://github.com/RayforceDB/rayforce/issues/2337)).

The same holds for an arm's side effects. In a `select` or an `update`, an arm that no row the query keeps takes is not run, so its effect does not happen. When the condition holds a whole-column verb such as `(> (reverse n) 1)`, neither arm runs over no rows, even if the condition is itself one value; a literal or scalar condition without such a verb, `(if true ...)`, still runs the arm it chooses. An arm that rows take runs once per row when its condition reads each row's own cell, and once for the query (once for each group under `by:`) when the condition is one value or holds a whole-column verb such as `(> (reverse n) 1)`. With `T` a table with `n` `[1 2 3]`, `(update {r: (+ n (if (> (reverse n) 0) (do (set c (+ c 1)) 1) (do (set d (+ d 1)) 0))) from: T})` gives `[2 3 4]`, adds 1 to `c` and leaves `d` unchanged; the direct call over `[1 2 3]` adds 1 to both ([#2858](https://github.com/RayforceDB/rayforce/issues/2858)).

The result type follows the promotion `if` has in a query: numbers promote, a temporal beside a number or another temporal type raises `type`. An arm of the wrong length raises `length`, and an arm that is neither a vector nor an atom raises `type`. A function has no cell to give a row: a row that takes one raises `type`, in a query too, and when no row takes it the answer is the other arm, `(if [false false] + [2024.01.01 2024.01.02])` the two dates ([#2294](https://github.com/RayforceDB/rayforce/issues/2294)). Under a `where:` only the rows it keeps are asked. A vector choice needs its fallback, so `(if [true false] 1)` raises `domain`.

In a chain, a boolean-vector condition chooses per row between its result and the rest of the chain, which is evaluated whole; a later condition that is a single value picks a whole result, as it does alone:

```lisp
‣ (if [true false false] [1 2 3] [false true false] [10 20 30] 0)
[1 20 0]
```

Inside a compiled lambda the per-row path runs on the tree walker, which has two limits that a scalar condition does not meet:

- `if`s written inside each other's then arms, each with a vector condition, share the tree walker's depth limit: about five hundred levels raise `limit`.
- A lambda that calls itself from an arm of an `if` with a vector condition holds one of the runtime's 64 scope frames per level, so about sixty levels of that recursion raise `limit` (`stack overflow`). The same lambda with a scalar condition recurses as far as any other, past two hundred levels. Prefer a loop or a fold over a mask to a recursive helper.

A condition that is a single value, or a vector of another type, is unchanged: it is tested as one truth value and only the arm it takes is evaluated.

A query's `if` gives one column, so its arms must have a common type. Two
numeric arms take the [promotion table](math.md#result-types) (`(if c i 1.5)`
over an i64 column is f64, also when no row takes the `1.5`; two exceptions
follow the example below). Two temporal arms of one type keep it, and a
temporal arm beside a null literal (`0N`, `0Nd`, `0Np`, ...) keeps its own
type, the null becoming its null. Arms of two different temporal types (any
two of DATE, TIME, TIMESTAMP and TIMESPAN) have no common type and raise a
`type` error, as a text arm beside a number does. So does a temporal arm
beside a numeric one (BOOL, U8, I16, I32, I64, F32, F64): the temporal arm's
raw count (days, ms or ns) is not a number of the other arm's kind. The rule
holds on every route of a query: an arm the planner cannot compile (it is
evaluated per row or per group), a `where:` predicate, a chain without a
fallback (a row no condition takes is `0`, an I64) and a nested `if`,
`(if p1 e1 (if p2 e2 en))`:

```lisp
‣ (set t (table [g d p] (list [0 1] [2024.01.01 2024.01.02] [2024.01.01D00:00:00.000000000 2024.01.02D00:00:00.000000000])))
‣ (select {from: t r: (if (> g 0) d p)})
error: type: if: branches mix DATE and TIMESTAMP
‣ (select {from: t r: (if (> g 0) d (as 'DATE p))})   ; convert one arm first
‣ (select {from: t r: (if (> g 0) d 0)})
error: type: if: branches mix DATE and I64
‣ (select {from: t r: (if (> g 0) (as 'I64 d) 0)})     ; the raw day count
```

When a query evaluates an `if` row by row, for example because an arm
holds a `do` with a `let` that the planner cannot compile, an arm no row
takes is not run, but its type can still set the result's: for an `if` that
is the output, or one directly in its arms, a float literal, or a local,
column or global holding a float, promotes an otherwise integer or BOOL
result to F64. Over `v` `[1 2 3 4]`, `(select {r: (if (> v 9) 2.5 (do (let q
v) (+ q 1))) from: t})` gives r `[2.0 3.0 4.0 5.0]`, as the direct call
does, and an `update` of the existing I64 column `v` with that `if` raises
`type`; cast it, `(as 'I64 (if ...))`, to keep the column's type
([#3506](https://github.com/RayforceDB/rayforce/issues/3506)).

There the rows still decide the type when the float arm is one the evaluator
has to run, or when the `if` is an argument of another call. With `v` as
`[1 2 3 4]`, `(if (> v 9) (* 0.5 v) (min v 3))` is the i64 column `[1 2 3 3]`
and `(+ 1 (if (> v 9) 2.5 (min v 3)))` is `[2 3 4 4]`, and the type changes
once a row takes the float arm. For f64 always, cast the integer arm:
`(as 'F64 (min v 3))`.

A condition that is one value for the whole column, such as `(> (count s)
2)`, takes one arm for every row, as outside a query, so its arms need no
common type: the `if` is the arm it takes, on every route
([#2104](https://github.com/RayforceDB/rayforce/issues/2104)). When both arms
are numbers and the planner runs the `if`, a column it takes keeps its own
type and a single value takes the promoted one. With `v` as `[1 2 3 4]`, `(if
(> (max v) 3) v 2.5)` is i64 and `(if (> (max v) 3) 7 (* v 2.5))` is f64.
Inside another call the `if` can have the promoted type: `(+ 1 (if (> (max v)
3) v 2.5))` is f64. Otherwise such an `if` answers as one whose other arm had
the taken arm's type: a single value taken beside a column arm is spread over
the rows, so an aggregate of it reads one value per row, as `(sum 1)` does.
The same holds with an effect in an arm. Over four rows, `(count (if (> (count
v) 9) (do (set n 1) v) 0))` is `[4]` in a select and `[4 4 4 4]` in an
`update` ([#2144](https://github.com/RayforceDB/rayforce/issues/2144)). In the
`update` and the select an effect in the arm taken runs once
([#2265](https://github.com/RayforceDB/rayforce/issues/2265)), and beside an
output read row by row the select gives the `update`'s value on every row
([#2512](https://github.com/RayforceDB/rayforce/issues/2512)). What counts as
an effect is any call not known to have none, such as a nested query, `eval`,
`rand` or a `map` of a helper. The direct call counts the one value: `1`. Inside
arithmetic, in a select and an `update` alike, and under `by:` in a select,
such an output with an effect counts the one value once. Under `by:` in an
`update`, an aggregate of such an `if`, whose tests read a column and have no
effect, with the effect in an arm's `do` before its last form, answers as the
same `if` without the effect, each group's rows and types included:
`(count (if (> (count v) 9) (do (set n 1) v) 0))` by a key of two groups of
two rows is `[2 2 2 2]`. Each group's value is made first, and the effect
then runs once in each group that takes that arm
([#2563](https://github.com/RayforceDB/rayforce/issues/2563)). Over arms
with no common type, a symbol or a string beside a column of numbers among
them, each group takes its arm there too, with the effect and without:
`(first (if (> (count v) 2) 'a v))` by a key of two groups of two rows is
`[1 2 1 2]`, as the `select` by the same key and each group's direct call
give. Until 2026-12 the `update` raised `type` there
([#2680](https://github.com/RayforceDB/rayforce/issues/2680)). An `if` with a condition per
row still needs a common type for its own arms: in the arm taken it raises as
above, in the arm not taken it is not run, and around such an `if` it raises
when that `if` gives the other type. Under `where:`, an arm written as a
vector, a literal such as `[1 2]` or a name holding one, still raises `type`
beside an arm of no common type, since such an arm is read against the rows
before the `where:`. A chain of several pairs reads as the `if`s it nests:
`(if (> (count v) 9) 0 (> (count v) 2) s 0)` is `[a b c d]`. Under `by:` a
condition that is one value of the rows it reads, such as `(== (first s)
'a)`, is read over each group's rows: each group takes its own arm, as the
call over that group's rows does, so a `select` answers one cell per group
and an aggregate of the `if` reads the arm its group took
([#2162](https://github.com/RayforceDB/rayforce/issues/2162)). An `update`
keeps one type for its column, so groups that took arms of two types raise
its group type error. An `if` whose
arms are all constants, inside another's arm, keeps its earlier answer, the
arm taken spread over the rows: `(if (> (count v) 2) 'x (if (> (count v) 9)
0 'x))` is `[x x x x]`:

```lisp
‣ (set t (table [v s] (list [1 2 3 4] ['a 'b 'c 'd])))
‣ (count (select {from: t where: (in s (if (> (count s) 2) s 0))}))
4
‣ (at (select {r: (if (> (count v) 9) s 0) from: t}) 'r)
[0 0 0 0]
‣ (at (update {r: (if (> (count v) 2) s 0) from: t}) 'r)
[a b c d]
‣ (select {r: (if (> (count v) 2) (if (> v 2) s 0) v) from: t})
error: type: if: branches mix SYM and I64
‣ (at (select {r: (if (> (count v) 9) (if (> v 2) s 0) v) from: t}) 'r)
[1 2 3 4]
```

Text arms keep the type of the text. String literals (`(if c "a" "b")`, the
same chain, or a nested `(if (> n 2) "a" (if (> n 1) "b" "c"))`) give a string (`STR`)
column, as a string literal standing alone in a select does, so the two
compare. A symbol arm, such as a symbol column or a `'b` literal, makes the
column symbols (`SYM`). Use string arms when the column is compared with
strings, and symbol arms when it is compared with symbols, joined on a symbol
key or stored as a symbol column:

```lisp
‣ (set t (table [n s] (list [1 2 3] ['a 'b 'a])))
‣ (set u (select {from: t s: s r: (if (> n 1) "a" "b") q: (if (> n 1) 'a 'b)}))
‣ (count (select {from: u where: (== r "a")}))    ; r is a string column
2
‣ (count (select {from: u where: (== q s)}))      ; q is a symbol column
1
‣ (select {from: u where: (== r s)})
error: type: =: incomparable operand types, got str and sym
```

A string column does not mix with symbols: `==` against a symbol raises
`type`, a join on a symbol key raises `type`, and `concat` with symbols gives
a list. `in` against a set of symbols raises nothing and matches no row, so
`(in r ['a])` over a string column `r` is always false: test it with
strings, `(in r ["a"])`, or convert it first, `(in (as 'SYM r) ['a])`.

Outside a query `if` evaluates one arm only, so its arms are never typed
against each other.

## Sequential Evaluation: do

`do` evaluates expressions in order and returns the last result. It gives
`let` bindings a block scope, at the top level and inside a function alike: a
`let` in a `do` hides an outer binding of the name until the `do` ends, and is
gone after it.

For the full name lookup rules, see [Names and scope](name-resolution.md).

```text
‣ (do
    (set x 10)
    (set y 20)
    (+ x y))
30
```

### `do` inside a query

Inside a query clause (`where:`, an output column, `update`, `delete`, a `by:`
key or an aggregate), a `do` of several forms runs its earlier forms **once per
query**, in order, over the selected rows: the rows `where:` keeps, or every row
without one. Its last form is then planned as if it stood alone, and the names a
`let` among the earlier forms binds are visible to it. `from:` and `where:` are
still evaluated once each. A global bound to `do`, `(set mydo do)`, is `do`
here too: `(mydo s v)` runs `s` once per query, as `(do s v)` does, and the same
holds for a global bound to `if`, `try`, `fn`, `quote`, `and` or `or`
([#2148](https://github.com/RayforceDB/rayforce/issues/2148)). A `let` or a
parameter around the query holding `if`, `and` or `or` is that form too
([#2513](https://github.com/RayforceDB/rayforce/issues/2513)).

```text
‣ (set T (table [a i g] (list ['x 'y 'x 'y] [1 2 3 4] [0 1 0 1])))
‣ (at (select {from: T where: (do (let k 'x) (== a k))}) 'i)
[1 3]
‣ (at (select {v: (do (let k (* i 10)) (+ i k)) from: T where: (> i 1)}) 'v)
[22 33 44]
```

- **Effects happen once.** A `set`, a helper that writes a global or a
  `println` among the earlier forms runs once for the query, not once per row
  or per group, except in a `do` evaluated for each group under `by:`
  (below), where it runs once per group.
- **Errors are raised.** A `raise`, a type error or an unknown name in an
  earlier form fails the query, as it would outside one.
- **A global vector reads as it does alone.** In a `select` without `by:`
  but with `where:`, an output that names a typed vector held by no column
  and no local (a global, say) reads it as the same output without the `do`
  does. Where that output reads it as a column (the output itself, the last
  form of a `do`, an element-wise builtin's argument such as `(+ y A4)`),
  one as long as the table is trimmed to the rows `where:` keeps and one of
  another length, but 1, is the `length` error; an aggregate's argument
  folds the kept rows of one as long as the table. With `A4` `[4 5 6 7]`
  over four rows and `where: (!= x 2)`, `(do (sum x) A4)` gives `[4 6 7]`
  and `(sum (do (sum x) A4))` 17, as `A4` and `(sum A4)` do. Elsewhere, as
  `in`'s set, `at`, `reverse` or an aggregate's input of another length,
  the vector is read whole, with or without the `do`. An `if` whose tests
  give one value and whose arms read no row still gives the arm it takes
  whole ([#3584](https://github.com/RayforceDB/rayforce/issues/3584)).
- **A `do` of literals is its last form.** When every earlier form is a
  literal (an atom, a vector or a quoted form, no name and no call), a
  `select` or an `update` reads the `do` as its last form written alone,
  unless that form may bind a name the `do` scopes (outside a `quote`
  and a `fn`): it names `let` or a builtin that runs code, such as
  `eval`, by any name, or calls a computed value, a dotted name or a
  container, a lambda written in place aside. In
  `(first (if (> (sum v) 5) (do 0 [3 5 6 7]) 0))` the vector, as long as
  the table, is read as a column, at the rows `where:` keeps, as without
  the `do`, and one of another length is the same `length` error
  ([#2569](https://github.com/RayforceDB/rayforce/issues/2569),
  [#2571](https://github.com/RayforceDB/rayforce/issues/2571)). So is a
  name, a quoted form or a call: `(do 0 G)`, `(do 0 (+ G 1))` and
  `(do 0 (if (> Z 0) G (til 4)))` read as `G`, `(+ G 1)` and the `if`.
- **A `do` with an effect stays a `do`.** An effect among the earlier forms
  keeps the `do`, and the effect runs once. In an `update` under `where:`,
  `first` or `last` of a one-value `if` whose tests read no column reads
  the arm it takes as the same `if` without the effect does. When that arm
  is such a `do`, its other earlier forms literals, and its last form is a
  written vector as long as the table (a literal, a quoted vector, a name
  holding one that is no column, a parameter or a local even of a column's
  name, or an inner `if` taking one), the vector is read at the rows
  `where:` keeps: with `where: (> v 1)` keeping the last three of four
  rows, `(first (if (> Z 0) (do (set n 1) [3 5 6 7]) (til 4)))` with `Z` 1
  is 5. So is an elementwise builtin's call or a cast (`as`) over such
  vectors and aggregates of a column: `(+ G 1)` there is 6. When the
  tests are known before the `if` runs, the arm is the one they pick before the effect
  runs; a test with no effect may be evaluated again for this, an effect
  never is. A last form that is another call, `(set G2 [3 5 6 7])` or
  `(til 4)` among them, is read whole, as is a
  `do` that keeps a `let`, a call or a name before its last form without
  the effect, a vector of another length, and, unless each arm it may take
  is written, an `if` whose test is not known before it runs: one the
  planner does not judge free of effects (an `(eval …)`, say), or one of
  an inner `if` with an effect of its own, after another effect, that is
  not a literal
  ([#2571](https://github.com/RayforceDB/rayforce/issues/2571)).
- **Under a test on an aggregate as well.** With a test such as
  `(> (sum v) 5)`, the update reads the rows `where:` keeps, and an effect
  arm's value is read as without the effect there too: a call of
  elementwise builtins, `til` and `as` that reads no vector of the rows,
  as `(til 4)`, and a `do` that keeps a `let`, a call or a name, whole.
- **A `let`'s value is a binding of the query.** Its provenance decides how the
  last form reads it, not its length. A value computed from the rows is
  column-like: it lines up with the selected rows, beside an aggregate, under
  `by:` and in `update … where:` alike, on in-memory and partitioned tables
  (under `where:` and `by:` together too: each group reads its own kept rows,
  [#2306](https://github.com/RayforceDB/rayforce/issues/2306); under `by:`
  of any keys and in `update … by:` over a partitioned table, which the
  query then reads in memory, the columns it reads, as its flat copy,
  [#2347](https://github.com/RayforceDB/rayforce/issues/2347),
  [#2348](https://github.com/RayforceDB/rayforce/issues/2348); over a
  partitioned table, such a query reads only the partitions its `where:`
  keeps, then the kept rows partition by partition, as the same select
  without the `do` does,
  [#2349](https://github.com/RayforceDB/rayforce/issues/2349)). An `if`
  whose condition is a boolean vector chooses per row, so its value is
  computed from the rows when its condition or an arm is:
  `(let c (if (> v 2) v 0))` is column-like as `(let c (* v 2))` is. Any
  other value follows the rule for a vector written in the query (a global, a
  parameter): it is a constant, and in an aggregate one as long as the table
  is read as a column ([Aggregate sources](../queries/select.md#aggregate-sources)).
  The name is never read as a column, and a `let` of a name the query also has
  as a column or a global hides it in that `do`'s last form only: the other
  clauses still read the column or the global.
- **A `do` in a helper's argument binds over the rows too.** Without
  `by:`, a `let`, or a `do` holding one, in the argument of a helper the
  planner does not inline (a named lambda, a closure or a lambda written in
  place) binds its value over the selected rows, and the helper is called
  once with the column, as `update` and the direct call call it:
  `(h (do (let c (sum v)) (- v c)))` reads the column's sum, and an
  aggregate of such a call, `(sum (h (do (let c (sums v)) c)))`, folds the
  direct call's value. So does a `let` below a builtin's call:
  `(- v (let c (sum v)))` subtracts the column's sum from each row. A
  helper with an effect then runs once. A `do`
  binding nothing, an effect and then a value, is still read row by row
  ([#2460](https://github.com/RayforceDB/rayforce/issues/2460)).
- **A nested `do` reads the outer `do`'s names.** When the last form is,
  or holds, another `do`, that `do`'s earlier forms run once over the
  selected rows too, after the outer ones, and read the names the outer
  `let`s bound, over in-memory tables as over partitioned ones:
  `(do (let r (* v 2)) (do (let c (* r 3)) c))` is the direct call's
  `(* v 6)`, with `where:` and `by:` too
  ([#2307](https://github.com/RayforceDB/rayforce/issues/2307)).
  A nested `do`'s `let` that binds no group's value runs over the whole
  selection, as the flat form does.
- **Under `by:`, a `do` holding a `let` of a group's value is each
  group's.** A `let` in an output's `do` whose expression reads the rows
  only inside an aggregate (`(sum v)`, `(hk (sum v))`), or reads such a
  name, binds a group's value
  ([#2240](https://github.com/RayforceDB/rayforce/issues/2240)). So does a
  `let` that reads the rows beside an aggregate (`(- v (avg v))`) or
  through a call that is not element-wise: a running call (`sums`,
  `deltas`), a whole-column verb (`asc`, `reverse`, `rank`) or a helper
  (`(f v)`) ([#2309](https://github.com/RayforceDB/rayforce/issues/2309)).
  A `do` holding one is evaluated as the direct call over each group's
  rows binds and reads it:
  - When every earlier form is `(let NAME (AGG EXPR))`, with `AGG` a
    builtin aggregate (`sum`, `avg`, `min`, `max`, `count`, `first`,
    `last`, `med`, `dev`, `var`) and `EXPR` a numeric column or arithmetic
    of numeric columns and numbers, each `NAME` bound once and no column's
    name nor called as a function, and the last form reads each `NAME`
    only through arithmetic (`+ - * / %`) and comparisons of numbers,
    never inside an aggregate or an `if`, the output is planned as its last
    form with each `let`'s expression written where its name is read:
    `(do (let c (sum v)) (- v c))` runs as `(- v (sum v))` does. It is
    written in inside a call too: `(sum (do (let c (sum v)) (- v c)))` is
    each group's `(sum (- v (sum v)))`.
    A `let` may also be `(let NAME (VERB EXPR))`, with `VERB` a
    whole-column verb `asc`, `desc`, `reverse`, `iasc`, `idesc` or `rank`,
    which reads each group's rows under `by:`
    ([Whole-column projections](../queries/select.md#whole-column-projections)); the last form then
    reads its `NAME` through arithmetic and comparisons as above, or as the
    argument of a builtin aggregate: `(do (let c (asc v)) (last c))` runs as
    `(last (asc v))` does.
  - Every other such `do` is evaluated for each group, all its forms over
    the group's rows: an effect in it runs once per group, in group order.
    An `update` with `by:` reads it so too, once over each group's
    columns, each `if` in it choosing per row, never row by row.
    It is evaluated as written: `first`, `last` or a helper's name bound
    by the `do` and then called is the bound value, as in the direct call.
    So is an output that holds such a `do`: in a call's argument, an
    aggregate's argument, an `if`'s arm, an `and` or `or` operand, a
    single-form `do` or a helper's argument, the whole output is evaluated
    as the direct call over each group's rows
    ([#2311](https://github.com/RayforceDB/rayforce/issues/2311)):
    `(sum (do (let c (sum v)) (if (> v 2) c 0)))` is each group's sum of
    its own arm, and an effect in the `do` runs once per group. A running
    call of a group's value raises as the direct call does:
    `(sums (do (let c (sum v)) (sum c)))` is `type`, `sums` of a number.
    So is a `try` around such a `do`, or around any `do` binding a group's
    value, since a `do` in a `try` is never written in: under `by:`,
    `(sum (try (do (let c (sum v)) (- c v)) 0))` is each group's sum, its
    `c` that group's, as the `try` alone is
    ([#2375](https://github.com/RayforceDB/rayforce/issues/2375)).
    An aggregate of a helper's call holding such a `do`, as
    `(sum (h (do (let c (sum v)) (sum c))))` or
    `(sum (h (do (let c (reverse v)) (sum c))))`, still raises `domain`, as
    an aggregate of an aggregate of the group, as its builtin twin
    `(sum (* (do (let c (reverse v)) (sum c)) 2))` does. Over no rows,
    a `where:` keeping none or an empty table, an aggregate of a helper's
    call holding such a `do` is the empty column of its aggregate's type,
    the builtin twin's: `(sum (h (do (let c (sums v)) c)))` is an empty
    `I64` column, and with `(let c (- v (avg v)))` an empty `F64` column.
    A `do` in a helper's argument
    is never written in either, so there too any `do` binding a group's
    value makes the output each group's direct call, a running call, a
    whole-column verb or a helper call in its `let` reading the group's
    rows: `(h (do (let c (reverse v)) c))` is each group's reversal, and a
    running call around such a `do` runs over the group's rows
    ([#2358](https://github.com/RayforceDB/rayforce/issues/2358)).
    A name bound and then called is its value when the call runs, so
    `(do (let sum (max v)) (let c (sum v)) (+ c sum))` raises `type`, as
    calling a number does.
  - A `do` whose last form is, or holds, a `do` binding a group's value,
    of the columns or of a name the outer `do` binds one per row, is such
    a `do` too: `(do (let r (* v 2)) (do (let c (sum r)) (- r c)))` is
    each group's `r` less its sum.

  A `do` whose `let`s bind no group's value (`(/ v w)`, `(+ v G)`, an
  element-wise builtin's call as `(abs v)`) is evaluated as before, its
  earlier forms once over the whole selection, and so is a `do` over no
  rows.

  A running call keeps its rule outside a `do`: written in an output under
  `by:` it runs over the whole table
  ([Running functions under `where:`](../queries/select.md#running-functions-under-where)),
  while bound by a `do`'s `let` it reads each group's rows, as the direct
  call does. With `k` `[1 2 1 2 1 2]` and `v` `[1 10 2 20 3 30]`, by `k`:

  | call | bound by a `let`, then `last` | written in the output, `last` | direct call per group |
  |---|---|---|---|
  | `sums` | `[6 60]` | `[36 66]` | `[6 60]` |
  | `(prior - v)` | `[1 10]` | `[-17 27]` | `[1 10]` |
  | `deltas` | `[1 10]` | `[-17 27]` | `[1 10]` |

  A `do` evaluated for each group reads a vector as long as the table, a
  global or a parameter, as the direct call reads it: whole, beside the
  group's rows, so `(do (let c (sums i)) (let d W) (+ i d))` raises
  `length`. Make such a vector a column of the table, `(update {w: W
  from: T})`, and read the column.

  Two forms still read the whole selection: a `do` inside a lambda
  written in place, and a group's value bound by `set` rather than `let`,
  `(do (set GG (max v)) (let r (* v GG)) r)`.

  ```text
  ‣ (set T6 (table [i g] (list (til 6) (% (til 6) 2))))
  ‣ (at (select {v: (do (let s (sum i)) (+ (sum i) s)) from: T6 by: g}) 'v)
  [12 18]
  ```

  `s` is each group's sum (6, 9), so each group gets twice its own sum.

These are the forms a clause always evaluates: the clause itself, a call's
arguments, the first argument of `and` and `or`, the condition of an `if`, and
an aggregate's argument. A `do` anywhere else is evaluated where it stands,
each time the code around it runs, and its earlier forms run with it:

- in an `if` arm, with the arm, as the `if` evaluates it: once per row that
  takes the arm in a projection or `update`, and once over every row in
  `where:`, where both arms are evaluated and the `if` then chooses per row. In
  `update`, an arm whose `do` aggregates raises `nyi`
  (`(do (let s (sum i)) (+ i s))`), as an `if` over a column that also
  aggregates does there;
- in a later argument of `and` or `or`, once, when that argument is evaluated;
- in a `try`, with the `try`: once per row in a projection, and, when it
  binds a group's value, once per group under `by:`, inside an aggregate or
  a call too
  ([#2375](https://github.com/RayforceDB/rayforce/issues/2375));
- in a helper's body, each time the helper is called: once per row in a
  projection when the planner does not inline it, once per group under `by:`.
  A helper whose earlier forms bind nothing but a `let` of a pure
  expression and name no parameter is written in place in a `select` or an
  `update` as a `do` of its forms, in an output or, when the forms have an
  effect, in the `by:` key, so they run once for the query and a form that
  reads a column reads the whole column, or the rows `where:` keeps, unless a name it would copy there is a parameter or `let` of the caller that the query sees
  ([#2074](https://github.com/RayforceDB/rayforce/issues/2074),
  [#2092](https://github.com/RayforceDB/rayforce/issues/2092)). This holds
  as well for a helper that a `select` hands a running call such as
  `(msum 2 v)`: its forms run once, as in the direct call
  ([#2153](https://github.com/RayforceDB/rayforce/issues/2153)).

Its earlier forms run there, so their effects happen and their errors are
raised. The one exception is an `if` arm in `update` that would otherwise
raise `nyi`. There, earlier forms that can neither raise nor have an effect
(a literal, a column, `count`, `first` or `last` of a column) are skipped,
and the arm is planned as its last form: `(update {v: (if (> i 2) (do (count
i) i) 0) from: T})` answers.

A `do` of one form is that form.

The order of evaluation is: `from:`; then the earlier forms of a `do` in
`where:`; then the earlier forms of each other clause, in the order the
clauses are written. `where:` itself is evaluated once, the first time one of
those forms reads a row, or else by the query after all of them have run. So
an output's earlier form that reads no rows (`(do (set n 0) …)`) runs before
`where:`'s own effects, such as a helper in the predicate that writes a
global.

See [#1650](https://github.com/RayforceDB/rayforce/issues/1650),
[#1612](https://github.com/RayforceDB/rayforce/issues/1612) and
[#1653](https://github.com/RayforceDB/rayforce/issues/1653).

## Iteration: while

`while` evaluates `cond`, and while it is truthy evaluates each body expression
in order, then tests again. It always returns null — it is a statement form,
run for effect.

```text
‣ (set n 5)
‣ (set total 0)
‣ (while (> n 0) (set total (+ total n)) (set n (- n 1)))
‣ total
15
```

It is the only iteration form that can stop early. `map`, `fold`, `scan` and
`prior` all consume their whole input, so a "repeat until done" loop written as
a fold over a fixed range pays that range's full length on every call, however
early the work finishes. `while` stops when the condition says stop, allocates
no range, and does not recurse — so it is not bounded by the stack depth a
recursive loop would hit.

The body may be omitted, in which case a condition with side effects is the
whole loop. That is the natural shape when there is no sequence to iterate over
in the first place:

```text
‣ (while (drain-one-batch))
```

Unlike `do`, `while` pushes no scope of its own. A `let` in the body binds in
the enclosing frame and therefore survives the iteration, which is what makes a
`let` usable as a loop variable inside a lambda:

```lisp
((fn [n]
   (let i 0)
   (let acc 0)
   (while (< i n) (let acc (+ acc i)) (let i (+ i 1)))
   acc) 4)                       ; => 6
```

When a fresh binding per pass is wanted instead, wrap the body in `do`, which
does push a scope:

```lisp
(while (< i 3) (do (let tmp (* i i)) (use tmp)) (set i (+ i 1)))
```

A loop whose condition never goes false runs until interrupted; Ctrl-C breaks
out of one at the REPL.

Unlike `if`, `while` tests a vector condition as one truth value: a non-empty
vector is true, so a loop over a vector whose cells all turn false still runs.

Inside a query, a `while` condition that is a vector (or a list) whose length is
the number of rows being evaluated (the query's rows, or the group's rows under
`by:`) is tested as a whole, so that a loop over the rows cannot run forever.
It does not matter what computes the vector: `(> v 15)` in a helper or a lambda
called with a column, `(and (> v 15) true)`, `(if (> v 15) true false)`, but
also a global, a constant or another table's column that happens to have that
length.

- A boolean vector true on every row is true.
- A boolean vector false on every row, or an empty one when there are no rows,
  is false, so the loop stops.
- A boolean vector true on some rows and false on others, or a vector of any
  other type, raises `nyi`: a loop cannot take a different number of passes
  for each row.

A vector of any other length, a single value, a `while` outside a query, and a
projection evaluated one row at a time are tested as before. Compared with
testing the vector as one truth value, which every query did before, three
cases now differ: a vector false on every row ends the loop where it used to
run it, a mixed boolean vector or a vector of another type raises `nyi` where
it used to count as true, and an empty vector in a query with no rows ends the
loop where it used to run it. A loop that only needs to know whether any or
every cell holds should test `(any c)` or `(all c)`, which are single values.
Write a loop over one row's value and call the helper from a projection,
where it runs once per row, or replace the loop with a vector expression.

## Bounded Iteration: times

`times` runs the body a fixed number of times and returns null.

```text
‣ (set n 0)
‣ (times 5 (set n (+ n 1)))
‣ n
5
```

The count is evaluated **once**, on entry, so the bound is fixed however the
body mutates whatever produced it:

```lisp
(set k 3)
(times k (set k (+ k 10)))      ; runs 3 times, not forever
```

A count of zero or less runs the body zero times rather than raising — a bound
that computes to empty is a no-op, not an error. A non-integer count is a type
error. Like `while`, `times` pushes no scope of its own, so a `let` in the body
binds in the enclosing frame; wrap the body in `do` when a fresh binding per
pass is wanted.

To loop over positions, give `times` a `[name count]` binding instead of a bare
count. The name takes `0`, `1`, …, `count - 1`, one value per pass:

```lisp
(times [i (count qty)]
  (alter 'qty set i (+ (at qty i) (at delta i))))
```

The index is bound like a `let`, in the enclosing frame, and keeps the last
index once the loop ends; a loop that runs no pass leaves it as it was. It is
set from the loop's own counter at the start of every pass, so a body that
rebinds the name changes it for the rest of that pass only, never the passes
that follow. The count follows the rules above: evaluated once, an integer,
nothing run when it is zero or less.

Reach for `times` when the number of passes is known up front and for `while`
when it is not. Neither allocates a sequence, so neither pays for a range that
exists only to be counted.

## Variable Binding: set and let

`set` creates a global binding. `let` creates a local binding scoped to the enclosing `do`:

```lisp
‣ (set x 42)
42

‣ (do (let y 10) y)
10
```

The variable `y` is not visible outside the `do` block.

Both return the value they bind, as the `42` above shows. Sent to another process through `.ipc.send`, that value is the reply: see [Remote assignments](../namespaces/ipc.md#remote-assignments) for assigning a large value without receiving it back.

## Lambda Functions: fn

Create anonymous functions with `fn`. Parameters are listed in square brackets:

```lisp
‣ (set add1 (fn [x] (+ x 1)))
‣ (add1 5)
6
```

Recursive lambdas use `self` to refer to the enclosing function:

```lisp
‣ (set fib (fn [n] (if (<= n 1) n (+ (self (- n 1)) (self (- n 2))))))
‣ (fib 10)
55
```

`self` is also a value: `(map self node)` recurses over a nested list. Inside a closure it is the closure itself, not the function that made it.

## Error Handling: try / raise

`raise` throws an error with an arbitrary value. `try` catches it and passes the value to a handler function:

```lisp
‣ (try (raise 42) (fn [e] e))
42

‣ (try (raise 42) (fn [e] (+ e 1)))
43

‣ (try (raise "boom") (fn [e] "caught"))
"caught"
```

An error the engine raises itself reaches the handler as a dict of its code and message, and, when it is about a builtin called with the wrong arguments, the call shape as `usage`:

```lisp
‣ (try (+ 1 "hello") (fn [e] e))
{code:type msg:"cannot add i64 and str" usage:"(+ <left: num, date, time, timestamp or timespan> <right: the same kinds>)"}
```

Match on `code`, the class of the error; `msg` is for people, and `usage` shows the call shape (see [Error Handling](../guides/errors.md#usage-lines)). An error that is not about a call, such as a bad value, has only `code` and `msg`.

An error raised inside a function also has `trace`, where it was raised: a list of `{file line col}` dicts, innermost first, the frames the uncaught report prints, at most 16 and then `{more: n}` (see [Where It Was Raised](../guides/errors.md#where-it-was-raised)). `raise` hands the handler its value, which has no trace:

```lisp
‣ (set f (fn [x] (+ x 'a)))
‣ (try (f 1) (fn [e] (at e 'trace)))
({file:"repl" line:1 col:16} {file:"repl" line:1 col:6})
```

If no error is raised, `try` returns the result of the body expression normally. Works inside lambdas compiled to bytecode.

### Fallback value

If the second argument is **not** a function, it is returned as-is as the fallback value on error (evaluated only when the body fails):

```lisp
‣ (try (raise "boom") 0)
0

‣ ((fn [data] (try (raise "boom") data)) 123)
123
```

A handler must accept the single error argument, so only a lambda or a unary builtin is *called* with the error; any other value (including a multi-argument builtin) is treated as a fallback value.

Nested lambdas capture visible lexical bindings when they are created:

```lisp
‣ (set make-adder (fn [x] (fn [y] (+ x y))))
‣ (set add7 (make-adder 7))
‣ (add7 5)
12
```

Inside the closure its captures are locals: a `let` of `x` rebinds it for that call only, and a capture named like a builtin is the callee, unless it captured a query's column, which does not hide the builtin as a call's head ([#2072](https://github.com/RayforceDB/rayforce/issues/2072)). See [Lambdas & the VM](syntax.md#lambdas-the-vm) for how closures compile.

## Early Return: return

`return` exits the innermost enclosing lambda early with the given value, whether it runs as bytecode or on the tree-walking interpreter:

```lisp
‣ (set f (fn [x] (if (< x 0) (return -1) (+ x 1))))
‣ (f -5)
-1
‣ (f 5)
6
```

The zero-arg form returns null:

```lisp
‣ ((fn [] (return)))
‣
```

`return` works inside `(try ...)`: the trap frame is unwound cleanly before the lambda exits.

```lisp
‣ ((fn [] (try (return 42) (fn [e] e))))
42
```

`return` only exits the lambda it is lexically inside — not any outer lambdas. There is no non-local return.

## Null Semantics

Nulls are sentinel-encoded in the payload (`INT64_MIN` for `i64`, `NaN` for
`f64`, and so on), not a separate bitmap. Typed null literals produce the
sentinel for their type:

| Literal | Type |
|---|---|
| `0Nl` | i64 null |
| `0Nf` | f64 null |
| `0Ni` | i32 null |
| `0Nh` | i16 null |
| `0Nd` | date null |
| `0Nt` | time null |
| `0Np` | timestamp null |

Null rules:

- `nil?` checks for null: `(nil? 0Nl)` → `true`
- All null forms are falsy in `if`
- All null forms are equal via `==`: `(== 0Nl 0Nl)` → `true`
- Typed nulls propagate through arithmetic: `(+ 0Nl 1)` → `0Nl`
- `println` and `show` return null (not printed in the REPL)

```lisp
‣ (nil? 0Nl)
; => true

‣ (+ 0Nl 1)
; => 0Nl

‣ (nil? (println "hello"))
; prints: hello
; => true
```

## Higher-Order Functions

Lambdas are auto-mapped over vectors when called directly. Use `map` for explicit element-wise application, `fold` for reductions, and `scan` for running accumulations:

```lisp
;; map applies a function to each element; same-type atom results
;; form a typed vector, anything else a list
‣ (map (fn [x] (* x x)) [1 2 3 4 5])
; => [1 4 9 16 25]

;; lambdas auto-map over vectors
‣ ((fn [x] (* x x)) (til 5))
; => [0 1 4 9 16]

;; fold reduces a vector with a binary function
‣ (fold + 0 (til 10))
; => 45

;; scan produces running accumulations
‣ (scan + [1 2 3 4 5])
; => [1 3 6 10 15]

;; fold-while stops as soon as the running result fails the predicate,
;; leaving the rest of the collection untouched
‣ (fold-while (fn [acc] (< acc 100)) + 0 (til 1000))
; => 105

;; where returns indices matching a condition
‣ (where (> (til 10) 3))
; => [4 5 6 7 8 9]
```

`map`, `fold`, `scan` and `prior` all consume their whole input. `fold-while`
is the one member of the family that can stop: the accumulator is offered to
the predicate before each step, and a falsy answer ends the fold and yields the
accumulator as it stands. The test happens before the first element too, so a
predicate that is false at the start returns the initial value untouched.
Elements are pulled one at a time, so a fold that stops after three steps costs
three elements however long the collection is.
