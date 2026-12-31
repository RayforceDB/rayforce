# Names and scope

Rayfall reads a name from the nearest binding visible at that expression. A
parameter or `let` binding hides a global of the same name. Inside a query, a
source column also hides a global; a parameter or `let` binding can in turn hide
that column. A builtin's name as a call's head is the exception: a column of
that name does not hide the builtin there (see [Names in queries](#names-in-queries)).

## Global and local bindings

`set` binds a global name. `let` binds in the current frame: the top level, a
function call, or a `do` block. Function parameters are local to
that call. At the top level `let` binds a global, so a restricted IPC request
(`-U`) is refused it with `access`, as it is `set`; a restricted request
binds only in frames it opens itself.

```lisp
(set x 10)
(do (let x 20) x)                 ; 20
x                                 ; 10
((fn [x] x) 30)                  ; 30
```

`do` pushes a frame, as the example shows, at the top level and inside a
function alike. A `let` inside it hides a binding of the same name outside
it, a parameter or an earlier `let` included, until the `do` ends; before
that `let` runs, the `do` still sees the outer binding. After the `do` the
name is what it was: the outer binding, else the global, else a name error.
This holds for a `do` passed as an argument and for one run again by a loop,
which starts with none of its earlier pass's `let`s
([#2060](https://github.com/RayforceDB/rayforce/issues/2060)):

```lisp
((fn [x] (do (let x 20)) x) 10)                 ; 10
((fn [] (do (let b 3) (do (let b 99)) b)))     ; 3
((fn [] (let b 3) (+ (do (let b 99) b) b)))    ; 102
((fn [] (do (let z 5)) z))                      ; name error: 'z' undefined
```

## A name in call position

A call's head is the value its name holds. A name holding a symbol is not
looked up again: the call raises `type`, naming the head and the symbol, at
the top level, in a function and in every query clause (`select` outputs,
`where:`, `by:`, `update`). Bind the function itself instead:

```lisp
(set k 'count)
(k [1 2])     ; type: head k holds the symbol 'count, which is not callable
(set k count)
(k [1 2])     ; 2
```

A function reads a global head's value each time it calls it, as a call at
the top level does. Rebinding the global, a builtin's own name included, is
seen on the function's next call, and inside the same call once the rebinding
has run, whatever the global held when the function first ran and whichever
thread rebinds it. The head is read before the arguments are evaluated:

```lisp
(set k count)
(set g (fn [] (k [1 2 3])))
(g)              ; 3
(set k first)
(g)              ; 1
(set k 'count)
(g)              ; type: head k holds the symbol 'count, which is not callable
(set k count)
(k (do (set k first) [5 6 7]))   ; 3: the head was read first
```

A `let` that hides the global in a frame, in an interpreted `do` or at the
top level of a script file, which runs as one `do`, is seen the same way by
the calls made under that frame, and only by them. `pmap` called under the
frame answers as `map` does: a function naming a hidden name runs its calls
on the calling thread. Any other thread keeps calling what the global holds.
In a query helper, distinguish the call head from a value it reads.
The head keeps its query lookup. A free numeric argument such as `abc`
in `(neg abc)` can see the interpreted frame even when a keyless aggregate
inlines the helper. A calling function's own parameters and local bindings
stay private (see [Names in queries](#names-in-queries)).

```lisp
(set k count)
(set g (fn [] (k [1 2 3])))
(g)                     ; 3
(do (let k first) (g))  ; 1
(g)                     ; 3: the frame is gone
```

A symbol written or computed in call position, such as `('f 1)`,
`((quote f) 1)`, `((first ['f]) 1)` or `((as 'sym "f") 1)`, and a dotted name
whose path holds a symbol call the function that symbol names, at the top
level, in a query and inside a function alike. The symbol is resolved as
`resolve` resolves it there, so inside a function it can name a parameter, a
`let` or a capture. The head is evaluated first and once; the call then takes
its arguments as the named function does, so a special form named this way
gets them as written, and a restricted request (`-U`) is refused a restricted
function named this way as it is the function written by name. A symbol that
names a name holding another symbol is not looked up again (`head is not
callable, got sym`):

```lisp
(set inc (fn [v] (+ v 1)))
((fn [] ((first ['inc]) 1)))       ; 2
((fn [inc] ('inc 5)) (fn [v] 0))   ; 0: the parameter
((fn [] ('if false (count) 2)))    ; 2
```

An argument list of an IPC request, live or replayed from the
journal, keeps the request rule: a name there holding a symbol calls what
the symbol names, and the list stays data when the symbol names nothing.

`while` does not push a frame on either route: a `let` in its body belongs to
the enclosing frame. A later `let` of the same name in that frame changes the
value subsequent reads see.

## Names in queries

A source column takes precedence over a global of the same name. To use a
global, bind it to a different local name before the query, or pass it as a
parameter to a helper. This holds for a column whose whole name is dotted:
over a table with a column `my.X`, `my.X` is that column, bare and in an
aggregate, with `by:` or without, also beside a column `my` and when a global
dict `my` has a member `X`; `(set myX my.X)` before the query keeps the member
at hand as `myX`. The column `my.X` hides only that name. With no column or
local named `my`, `my` still reads the global dict, `my.Y` reads its other
member, and `(at my 'X)` reads the dict's own `X`, including in grouped
`select` and `update` outputs
([#3522](https://github.com/RayforceDB/rayforce/issues/3522)).
An accessor still comes first: with a date column `d`, `d.dd`
is the day, also beside a column named `d.dd`
([#3132](https://github.com/RayforceDB/rayforce/issues/3132)).
A local parameter or `let` named like a column hides
that column. A column handed to a helper is the column whatever the global of
its name holds: with `(set f (fn [x] x))`, a column `f` passed to a helper,
`(h f x)`, answers as with no global `f`, where it was read row by row
([#2346](https://github.com/RayforceDB/rayforce/issues/2346)).
A call's head is the function its name holds, as outside a
query: an aggregate is an aggregate under any name (an alias, a parameter, a
`let`), and a name rebound to another function is that function. In a
`where:` and the outputs the planner compiles, the arithmetic, the
comparisons, `and`, `or`, `in`, `like` and the unary builtins of its lowering
tables (`neg`, `sums`, `deltas`, `ratios`, `fills`, `not`, `sqrt`, ...)
are lowered by the function the name holds: an alias of `deltas` or `+` is
lowered as the builtin, and `sums` bound to a function of the user's or
`ratios` bound to `count` is called as that function
([#2140](https://github.com/RayforceDB/rayforce/issues/2140)). `within`,
`substr`, `replace`, `concat`, `xbar`, `trunc`, `fill` and `as` go by the
function too, in a `where:`, the outputs and an `update`: their own names
are lowered while they hold the builtin, and so is a global alias of one
other than `concat`, which no column of the queried table hides, so beside
an aggregate `(GW 2 (list 1 3))` with `GW` bound to `within` is one value
as `(within 2 (list 1 3))` is, where it was one value per row
([#2740](https://github.com/RayforceDB/rayforce/issues/2740)); an alias of
`concat` is called by the evaluator; and a function of the user's bound to one of those names is
called there, and `within` bound to `==` is `==`,
`(within s ['a 'b])` raising `length` over a longer column as the direct
call does, where the builtin ran before
([#2157](https://github.com/RayforceDB/rayforce/issues/2157)). A column
named like a builtin (`count`, `max`, `first`, `+`, `in`, `reverse`,
`distinct`, `if`) does not hide the builtin a head names, on every route: a
keyless `select`, an `update`, a `where:`, the outputs and keys of `by:`,
over in-memory, splayed and parted tables (whose partition column `date`
does not hide `date`), inside a helper the query calls, inlined or not, and
inside a lambda written in the query, which captures the column. An output
named like a builtin does not hide it either. Everything else about the
column stays: used as a value, `(+ reverse 1)` or `(count reverse)`, the name
is the column; a user's global, an alias of a builtin included
(`(set rv reverse)`), stays hidden by a column of its name
([#2070](https://github.com/RayforceDB/rayforce/issues/2070)); and a
parameter or `let` of the name is what it holds, called as the head
([#2072](https://github.com/RayforceDB/rayforce/issues/2072)), and a
select or update without `by:` answers as it does over a table without
that column: with a column `pq`, `((fn [pq] (select {r: (pq n) from: t})) reverse)`
reverses the whole column `n`. Not so when the query uses a function
written elsewhere, the one `pq` holds included, that is recursive or whose
body has a name, other than its parameters, that the caller has a local
for: that query calls `pq` row by row where it did before
([#2370](https://github.com/RayforceDB/rayforce/issues/2370)):

```lisp
(set t (table [n g reverse] (list [1 2 3] ['p 'q 'p] [10 20 30])))
(select {r: (reverse n) from: t by: g})   ; r is (list [3 1] [2])
(select {r: (+ reverse 1) from: t})       ; r is [11 21 31]
```

Whether the global is the builtin is told by the object it holds, not by
whether it was ever written: a name set back to its own builtin,
`(set keep reverse) (set reverse keep)`, is still `reverse` and wins over a
column of its name on every route, as before it was set, while an alias
holds a builtin of another name and stays hidden
([#2225](https://github.com/RayforceDB/rayforce/issues/2225)). Over no
rows, and under a `where:` that keeps none, such a call raises what its
rows raise ([#2052](https://github.com/RayforceDB/rayforce/issues/2052)):
a head a column hides, `(gif (> i 2) 1 0)` with `(set gif if)` over a table
with a column `gif`, raises `head is not callable` as each row does (a
dotted name, `my.gif` under a column `my`, the `name` error), and an `if` a
parameter or a `let` holds raises its condition's error, where each gave
the empty column. A parameter or a `let` holding another builtin is that
builtin here too: with `G` bound to `til`, `(G [7 7 3])` over no rows raises
`type`, as `(til [7 7 3])`, a global bound to `til` and the same query over
rows do, where it gave the empty column; one holding a dict, a list or a
lambda is left to the rows
([#2523](https://github.com/RayforceDB/rayforce/issues/2523)). So it is whatever the global holds, `(rv n)` with
`(set rv reverse)`, and wherever every row makes the call: inside another
call, an aggregate, a helper or a lambda written in place
([#2371](https://github.com/RayforceDB/rayforce/issues/2371)). An arm of an
`if` is run only for a row that takes it, so over no rows it raises
nothing. Left to the rows are a column of lists, which may hold a function
a row calls, a closure under `by:`, an `and` or an `or`, and a helper whose
body calls a hidden alias of a builtin such as `reverse`. So is, in a
`select` with `by:`, an output that reads an earlier output or holds an
aggregate, which is evaluated over the groups, where the column is not bound
and the global is called, and a hidden global with an effect.

A global bound to the special form `if`, `do`, `try`, `fn`, `quote`, `and`
or `or`, such as `(set myif if)`, is that form in a query as it is outside
one: a call whose head names it, in a clause or in a helper the query calls,
is planned as the form written under its own name, so a helper whose value is
`(myif c a b)` is written in place as one whose value is `(if c a b)`, and its
statements run once. A parameter, a `let` or a local of the caller named like
it, and a column of its name, hide it as for any other alias, and the hide
reaches the whole query: a parameter or a `let` of that name anywhere in it
plans every call of the alias in the query as written, while another alias
is still its form. A global bound
to `let` binds nothing, in a query and outside one: `(mylet y 1)` is a call
and `y` stays unbound. A global bound to `and`, `or` or `quote` is that form
even after the form's own name is rebound to something else
([#2148](https://github.com/RayforceDB/rayforce/issues/2148)).

A helper's body sees the source columns the same way, whether the
query calls it directly or a higher-order builtin such as `map`, `fold` or
`scan` calls it, and whether it is named or fetched at run time:

```lisp
(set f (fn [v] (+ v price)))
(select {r: (map f [1 2]) from: trades})  ; r is (list [11 12] [21 22])
```

A helper the planner does not inline (one that first calls another lambda,
or calls itself) is called once per row and reads one cell of each column.
`str-find`, `in`, `not-in` and the comparisons tell that cell from a plain
atom, so where they take one operand to be a column, as the inlined body
does, they still do: with `s` a symbol column, `(str-find 'x s)` there is the
`type` error it is written in the query, and so is a quoted name, `'s`
([#2043](https://github.com/RayforceDB/rayforce/issues/2043)). They still
answer one row at a time: where the inlined body applies the verb to the
whole column, the per-row helper can give another value or no error, as
`(str-find s c)` and `(in 'x s)` do. A helper whose body applies a
whole-column verb or an aggregate to a column it reads by name, `(count s)`,
`(reverse n)`, `(sum n)`, is not called per row: it runs once over the whole
column, as the inlined body does
([#2047](https://github.com/RayforceDB/rayforce/issues/2047), see
[whole-column projections](../queries/select.md#whole-column-projections)). A
cell the helper keeps or returns is an ordinary value once the call returns.

```lisp
(set price 100)
(set trades (table [price] (list [10 20])))
(select {p: price from: trades})  ; p is [10 20], from the column
```

A later projection can read an earlier output alias in the same `select`:

```lisp
(select {p: price q: (+ p 1) from: trades}) ; q is [11 21]
```

The alias is bound after its own expression. `where:` and `by:` use the source
table rather than projection aliases. A sort key (`asc:`, `desc:`) names a
column of the result: an output alias wins, and a source column is used only
when no output has that name.
A quoted symbol used as data can also name a column in query context. See
[Select](../queries/select.md) for these query-specific rules.

Every name a program writes is its own in a query. The values the planner
keeps for itself (a `do`'s `let`s, a running call, an `if`, a decomposed
aggregate, an aggregate read beside an alias under `by:`, a computed
`by:` key) are kept under names no program can write, so a column, a
global, a `let`, a parameter or an output named `#do0`, `#run0`,
`#ifcol0`, `__ha0`, `__ad0` or `__by_key` is an ordinary name: the
query answers as with any other name, and an output or a column of that
name stays in the result
([#2361](https://github.com/RayforceDB/rayforce/issues/2361)).

## Closures

A closure captures the local bindings visible where its `fn` is written
that its body names. It captures every one when the body uses `eval` or
`resolve`, or calls a name that holds `eval` or `resolve` when the closure
is made: a global or local alias, or a dotted name
([#2785](https://github.com/RayforceDB/rayforce/issues/2785)). A
caller's local cannot replace a *captured* binding. An uncaptured name is
resolved when the closure runs: it can see a later global `set`, or an ordinary
local in an interpreted caller's frame.

```lisp
(set g 1)
(set make (fn [x] (fn [] (+ x g))))
(set f (make 10))
(set g 2)
(f)                               ; 12: captured x, current global g
```

For an uncaptured function name, the caller's interpreted local can win:

```lisp
(set namedfn (fn [v] (+ v 1)))
(set closedfn (fn [v] (namedfn v)))
(do (let namedfn (fn [v] 99)) (closedfn 3)) ; 99
```

`eval` and `resolve` inside a function body can see that body's locals and
captures, by whatever name they are reached: a global bound to `eval`, a
parameter or a `let` holding it, one bound after the function was made, or
a dotted name, as by their own names
([#2785](https://github.com/RayforceDB/rayforce/issues/2785)). In the text of
a query or another form the function evaluates, a lambda written there
included, `eval` reached through another name reads the global of a name
the text does not name itself, on every row. Inside a
closure, `eval` sees every local of the frame the closure was made in,
by its own name or through a name the closure calls that holds `eval` (or
`resolve`) when the closure is made, since the closure then captures them
all. What that name holds when the closure is made decides: a local of the
name shadows a global alias, and a name bound to `eval` only after the
closure was made, or the closure's own parameter called with `eval`, sees
only what the closure captured (the locals its body names); a name it
captured nothing for reads the global. A closure whose calls reach no
`eval` or `resolve` keeps only the locals its body names.

```lisp
(set E eval)
(set A1 99)
(set mk (fn [] (let A1 6) (fn [] (E (parse "A1")))))
((mk))                                    ; 6, as (eval (parse "A1"))
(((fn [] (let A1 6) (fn [K] (K (parse "A1"))))) eval)  ; 99: K is a parameter
(set L neg)
(set c ((fn [] (let A1 6) (fn [] (L (parse "A1"))))))
(set L eval)
(c)                                       ; 99: L held neg when c was made
```

`(resolve 'x)` reads the currently visible binding of `x`; `eval`
evaluates a parsed expression in the current context. A `let` in the
evaluated text binds where a `let` written there would: in the innermost
`do` around the `eval`, else in the function's frame. The code after it, a
later `eval` and the functions it calls see the name, a name the function
never binds included, until that `do` or the call ends, and a closure made
after it captures the value it has then. Every name the text binds is kept,
however many, and a function called after it that ends early through
`return` or `try` leaves them in place. When there is no memory or scope
depth left to keep them, the `eval` raises `oom` or `limit` instead of
dropping a name. The same holds for
a `let` called through a quoted head, `('let 'x 3)`
([#2081](https://github.com/RayforceDB/rayforce/issues/2081)):

```lisp
((fn [x] (list (do (eval (parse "(let x 5)")) x) x)) 10)   ; [5 10]
((fn [] (eval (parse "(let w 3)")) w))                     ; 3
(((fn [] (eval (parse "(let w 3)")) (fn [] w))))           ; 3
```

## Mutating a named table

The quoted-symbol forms of `insert` and `alter` resolve the name to the
innermost visible local or parameter, then to a global, and publish their
result back to that same binding. They amend a sole-owned local in place; a
shared value (an alias, a capture, a slice) is copied first, so its other
holders do not see the write. An unbound target is an error, and an error
never redirects a local write into a same-named global:

```lisp
(do (let local_t (table [x] (list (til 2))))
    (insert 'local_t (list 3))
    (count local_t))                 ; 3, amended in place
```

This holds when the call's head is the literal `insert` or `alter`, or a
global alias of one, such as `(set ins insert)`, bound when the function is
compiled. A mutator reached through any other head (a parameter, a `let`, a
dotted head, a computed head, or a name unbound at that time) is an ordinary
callee: a quoted target resolves as a global and a computed target publishes
nothing, whether the function is compiled or left to the tree walker. See [`insert` / `upsert`](syntax.md#insert-upsert).

`upsert` is unchanged: its quoted form still writes back to a global name
when it rebuilds the result, so for a local table use the value-returning
form and bind its result explicitly.

Names beginning with `.` are reserved for system namespaces such as `.sys`
and `.db`; ordinary dotted names cannot be rebound, and parameters cannot
use reserved names. The five connection-hook slots `.ipc.on.open`,
`.ipc.on.close`, `.ipc.on.sync`, `.ipc.on.async`, and `.ipc.on.auth` are the
exception: `set` installs a hook and `del` clears it. See
[IPC Connection Hooks](../storage/ipc-hooks.md).
