# Error Handling

Rayfall provides structured error handling through `try` and `raise`, three distinct null representations for missing data, and consistent error propagation rules. This guide covers every pattern you need for robust Rayfall programs.

## 1. try/raise Basics

The `try` special form evaluates an expression and, if it produces an error, calls a handler function with the error value. The `raise` function creates an error explicitly.

### Basic Syntax

```text
(try expr handler)
```

- **expr** — the expression to evaluate
- **handler** — a function that receives the error value if `expr` fails

Both arguments are passed unevaluated (`try` is a special form). The handler is only evaluated and called if `expr` produces an error.

### Catching a Type Error

```lisp
(try
  (+ 1 "hello")
  (fn [err] (println "caught:" err)))
; caught: {code:type msg:"cannot add i64 and str" usage:"(+ <left: num, date, time, timestamp or timespan> <right: the same kinds>)"}
```

When an error occurs without an explicit `raise`, the handler receives a dict of what the engine raised: `code`, the error's class as a symbol (`'type`, `'io`, `'name`, ...), and `msg`, its message as a string (`""` when the error carries none). An error from a builtin called with the wrong arguments also has `usage`, the call shape as a string (see [Usage Lines](#usage-lines)): a field of its own, so `msg` is exactly what the builtin wrote and nothing has to be cut off it to compare it. The REPL prints the same error as `error: type: cannot add i64 and str; usage: (+ <left: num, date, time, timestamp or timespan> <right: the same kinds>)`. An error raised inside a function also has `trace`, where it was raised (see [Where It Was Raised](#where-it-was-raised)). So a long-running process can report what failed and carry on:

```lisp
(set safe (fn [f x]
  (try (f x)
    (fn [e] (dict ['error] (list (format "%: %" (at e 'code) (at e 'msg))))))))
(safe (fn [x] (+ x 'a)) 1)
; => {error:"type: cannot add i64 and sym"}
```

If the dict itself can't be built because memory has run out, the handler gets `null` instead.

### Where It Was Raised

An error raised inside a function carries its frames in `trace`: a list of dicts `{file line col}`, innermost first, the same frames the uncaught report prints (see [How Errors Display in the REPL](#how-errors-display-in-the-repl)). The first is the point in the body that failed, then each call that led to it, up to the `try`: the call site in the body that holds the `try`, or the top-level call when the `try` is at the top level. `file` is the script's path as it was given, or `repl` for text typed or sent without one; `line` and `col` count from 1, as in the report.

In a script `report.rfl`, run with `rayforce report.rfl`:

```lisp
(set inner (fn [x] (+ x 'a)))
(set outer (fn [x] (+ 1 (inner x))))
(println (try (outer 5) (fn [e] (at e 'trace))))
; [{file:"report.rfl" line:1 col:20} {file:"report.rfl" line:2 col:25} {file:"report.rfl" line:3 col:15}]
```

Each line typed at the REPL is a text of its own, so there every frame is on line 1 of `repl`.

A function a builtin calls back (the function given to `map`, `fold` or `pmap`) adds its frames the same way. At most 16 frames are kept; when there are more, a last element `{more: n}` gives the count of the rest. The frames hold no source text and no function names.

There is no `trace` key when nothing was raised inside a function: an error in an expression at the top level, such as `(try (+ 1 'a) (fn [e] e))`, gives `{code msg usage}` only, and an error inside a function that was built without its source text (`(eval (parse "(fn ...)"))`) has a frame only for the call site that called it. A `raise` hands the handler the raised value itself, so it has no trace. A handler that is a plain value builds no dict and no trace, so a `try` used as a fallback in a loop costs nothing more than before.

### Errors From a Server

An error that comes back from a server over IPC has the server's frames as `remote`, next to `trace` (the frames on this side, when `.ipc.send` was called inside a function). They have the same shape as `trace`: where the server raised it, then each call up to the request, ending with the request's own text (`repl`, line 1):

```lisp
(set h (.ipc.open "127.0.0.1:5100"))
(try (.ipc.send h "(outer 5)") (fn [e] (at e 'remote)))
; (list {file:"srv.rfl" line:1 col:20} {file:"srv.rfl" line:2 col:32} {file:"repl" line:1 col:1})
```

A server started with `-U` sends only the frames in the request's own text (the text it parsed for this request, not other text that is the same), and one `{hidden: n}` in place of the frames of its own code, with no file, line or name of them:

```lisp
(try (.ipc.send h "(+ 1 (outer 5))") (fn [e] (at e 'remote)))
; (list {hidden:2} {file:"repl" line:1 col:6})
```

The REPL prints the server's frames under the error line, escaped as every error line is (see [Text from elsewhere in an error line](#text-from-elsewhere-in-an-error-line)):

```text
error: name: 'column' undefined
  on server: srv.rfl:1:20
  on server: srv.rfl:2:32
  on server: repl:1:1
```

A server that predates this sends no frames, and the error has no `remote` key. The wire details are in [IPC & Serialization](../storage/ipc.md#errors-with-the-servers-frames).

!!! note "Division by zero is not an error"

    Unlike many languages, `(/ 10 0)` does **not** raise — it returns a
    typed null (`0Nf`). Use `nil?` to detect it, not `try`.

### Raising Custom Errors

```lisp
(try
  (raise "invalid input")
  (fn [err] (println "error:" err)))
; error: "invalid input"
```

With `raise`, the handler receives the exact value you raised — a string, number, or any Rayfall object.

### Returning a Default Value

```lisp
(try
  (+ 1 "hello")
  (fn [e] -1))
; => -1
```

The result of `try` is either the successful result of `expr` or the return value of the handler. This makes `try` an expression you can embed anywhere.

### Raising Structured Errors

```lisp
;; raise any value, not just strings
(try
  (raise 42)
  (fn [e] (+ e 8)))
; => 50
```

You can raise any Rayfall value. The handler receives it directly, so you can raise numbers, vectors, or even tables if you want structured error information.

### When No Error Occurs

```lisp
(try
  (+ 2 3)
  (fn [e] 0))
; => 5
```

If the expression succeeds, the handler is never called and the result passes through unchanged.

## 2. Error Types

Rayfall produces several categories of runtime errors. Understanding these helps you write better handlers.

### Type Errors

Occur when an operation receives the wrong argument type:

```text
(+ 1 "hello")
; error: type: cannot add i64 and str; usage: (+ <left: num, date, time, timestamp or timespan> <right: the same kinds>)
```

Arithmetic, comparison, and most builtins check argument types and produce type errors for mismatches.

### Arity Errors

Occur when a function receives the wrong number of arguments:

```text
(+ 1)
; error: arity: +: takes 2 arguments, got 1; usage: (+ <left: num, date, time, timestamp or timespan> <right: the same kinds>)
```

### Usage Lines

A builtin called with the wrong arguments gives the call shape in `usage`, a field of the error next to
`code` and `msg`: each argument's name and type, in the order the builtin takes them, so a caller (a person
or a program) sees what to change without looking the function up. `msg` is unchanged, what the builtin
wrote; the REPL prints the usage after it, and `try` hands it to the handler as the dict's third key:

```text
(top [5 1 9 3])
; error: arity: top: takes 2 arguments, got 1; usage: (top <x: vector> <n: int>)

(try (top [5 1 9 3]) (fn [e] e))
; {code:arity msg:"top: takes 2 arguments, got 1" usage:"(top <x: vector> <n: int>)"}

(try (mavg [1 2 3] 2) (fn [e] (at e 'usage)))
; "(mavg <window: int> <x: numeric vector>)"
```

Match on `code` for the class of the error and read `usage` to show the shape; do not match on the text of `msg`.

The order differs between builtins (`mavg` takes its window first, `top` its vector first), which is
what the usage line is for. Where a builtin gets its arguments in the wrong order the message says so:

```text
(take 3 [1 2 3])
; error: type: take: the collection comes first and the count second, but the first argument is the count (i64) and the second is I64; write (take <collection> <count>)
```

Only errors about the call get a usage line (`type`, `length`, `rank`, `arity`, and a `domain` error
about the argument list). An error from a bad value, such as an index out of range, does not. An error
raised by code a builtin runs (a function given to `map`, an expression given to `eval`) keeps the usage
of the builtin that failed, not that of the one that ran it.

### Domain Errors

Occur when arguments have valid types but invalid values:

```text
(as 'i64 "not-a-number")
; error: domain — cannot parse str as i64
```

Note that some operations you might expect to be domain errors are not.
Division by zero returns a typed null rather than raising:

```lisp
(/ 10 0)
; => 0Nf   (not an error)
```

And `take` has the signature `(take list count)` — list first, count second.
Over-taking **cycles** the list rather than truncating:

```lisp
(take [1 2 3] 5)
; => [1 2 3 1 2]   (wraps around, does not stop at 3)
```

### User-Raised Errors

Any error you create with `raise`:

```text
(raise "custom error message")
; error: domain: custom error message
```

Internally, `raise` stores your value and triggers a domain error. The `try` handler receives the stored value. When nothing catches it, the REPL, the script runner and a timer callback print the value after the code: a string as is, a table as `<table RxC>`, anything else in the REPL's display form, cut with `..` when long.

### Access Errors (Restricted Mode)

In restricted evaluation mode (used for IPC), certain functions are blocked, and so is any binding outside a frame the request opened itself (a top-level `let` or `times` loop variable):

```text
; on a restricted server connection:
(.sys.exec "rm -rf /some/path")
; error: access — restricted
```

### How Errors Display in the REPL

Unhandled errors print with a category prefix:

```text
rf> (as 'i64 "x")
error: domain

rf> (+ 1 "x")
error: type
```

Errors are terminal — an unhandled error stops evaluation of the current expression and returns to the REPL prompt.

An error raised inside a function, and any error the parser reports, also prints where it happened: the file (or `repl` for text typed or sent without one), the line and column, the source line, and a marker under the point. For a parse error that point is the start of the expression the parser could not read, here a vector literal whose elements do not mix:

```text
  × Error: domain

   ╭─[report.rfl:3:8]
 3 │ (set c [a 20])
   │        ▲
   │        ╰─ domain: parse: vector literal mixes incompatible element types
   ╰─ in parse
```

The same applies to a script run with `rayforce file.rfl`, a file read with `load`, and the text given to `parse`. A client that sends text over IPC receives the error's kind and message, and the server's frames (see [Errors From a Server](#errors-from-a-server)).

Lines and columns count from 1, and a column counts characters, so a tab or a character such as `é` or `日` is one column. The marker keeps its place under the point whatever comes before it on the line: the line's tabs are repeated, a wide character such as `日` or `🚀` takes two cells, and a combining mark such as the accent in `é` written as `e` and U+0301 takes none. The width of each character comes from a table of the standard wide and zero-width Unicode ranges, one character at a time: a sequence that a terminal draws as one symbol, such as an emoji joined with U+200D, may still shift the marker. A very long line is shown as the part around the point, cut with `...`, and its column is still exact; a parse error has its line and column however long the line or the file.

### Text from elsewhere in an error line { #text-from-elsewhere-in-an-error-line }

What an error line or report prints comes partly from elsewhere: the error's message (a server's, or a string given to `raise`), the usage, a file name, a line of source. So that none of it can drive the terminal (move the cursor, change colours, set the title), the REPL, a script, a timer's error and the remote session (`.repl.connect`) write it escaped, the same on a terminal, in a file and down a pipe. So do the other diagnostics that print text from outside: the command line's errors (an unknown option, a bad value, a script or bind address that fails), the journal's messages (its paths, a replayed request's error), an unknown REPL command as typed, the names `:env` and `:h` show, and the developer traces:

- a control byte (below 0x20) or DEL as `\n`, `\r`, `\t` or `\NNN` in octal, as a string inside a printed list or dict spells it;
- a byte that is not part of well-formed UTF-8, and a C1 control character (U+0080 to U+009F, which some terminals act on), as `\NNN` for each byte;
- everything else as it is: text in any script, emoji, combining marks, and backslashes.

```text
rf> (raise "red\033[31m alert\r")
error: domain: red\033[31m alert\r
```

The tabs of a source line are kept, and the marker under it counts an escaped byte as the width of its spelling, so it still points at the failing character. The header's column is the character's column in the source, as `try` reports it.

Values are not error lines: a string shown at the prompt, `println` and `show` print text as it is, as before, and so does the output a server's request printed in a remote session.

## 3. Null Propagation

Missing data is a first-class concept in Rayforce. There are three distinct null forms, each with different behavior.

### The Three Null Forms

!!! note "Quick reference"

    - **RAY_NULL_OBJ** — the void return value (from `println`, `show`)
    - **Typed nulls** — `0Ni` (int), `0Nf` (float), `0Nd` (date) — missing values in data
    - **Vector null sentinels** — type-correct sentinel values in vector payloads

### Typed Null Literals

Typed nulls represent missing data within a specific type. They look like values but carry a null flag:

```lisp
;; Typed null literals
0Ni   ; null integer
0Nf   ; null float
0Nd   ; null date
```

### Null Propagation Through Arithmetic

Typed nulls propagate through arithmetic — any operation involving a typed null produces a typed null:

```lisp
(+ 1 0Ni)
; => 0Nl (promoted to i64 null because 1 is i64)

(* 3.14 0Nf)
; => 0Nf

(+ 0Ni 0Ni)
; => 0Ni
```

This is the standard SQL/database behavior: null in, null out. It prevents silent corruption of calculations with missing data.

### RAY_NULL_OBJ (Void Return)

Some operations like `println` and `show` return a void null. This is different from typed nulls — using it in arithmetic produces a type error, not propagation:

```text
(set x (println "hello"))
; hello
(+ x 1)
; error: type
```

### Nulls in Vectors

Vectors track null elements with type-correct sentinels plus the `RAY_ATTR_HAS_NULLS` hint. Null elements propagate through vectorized operations:

```lisp
; The null literal must match the vector's element type (0Nl for i64).
(set v [1 0Nl 3 4 0Nl])
(+ v 10)
; => [11 0Nl 13 14 0Nl]
```

### All Nulls Are Falsy

Every null form — void null, typed nulls, and null vector elements — evaluates to false in conditional contexts:

```lisp
(if 0Ni "truthy" "falsy")
; => "falsy"

(if 0Nf "truthy" "falsy")
; => "falsy"
```

### Testing for Null with nil?

The `nil?` function detects all null forms:

```lisp
(nil? 0Ni)
; => true

(nil? 42)
; => false

(nil? (println "x"))
; x
; => true
```

`nil?` is one of the few functions that safely handles the void null without producing a type error.

### Null Propagation in Arithmetic

Arithmetic with typed nulls propagates the null through:

```lisp
(+ [1 0Nl 3] [10 20 30])
; => [11 0Nl 33]  — null element stays null

(sum [1 0Nl 3])
; => 4  — aggregates skip nulls
```

## 4. Defensive Patterns

Practical patterns for writing Rayfall code that handles edge cases gracefully.

### Check for Null Before Operating

```lisp
(set val 0Ni)  ; could be a result from a lookup
(if (nil? val)
  0
  (* val 2))
; returns 0 for null, otherwise doubles the value
```

### Default Value Pattern

```lisp
;; define a "default" helper
(set with-default (fn [x d]
  (if (nil? x) d x)))

(with-default 0Ni -1)
; => -1

(with-default 42 -1)
; => 42
```

### Safe Division

```lisp
(set safe-div (fn [a b]
  (if (== b 0)
    0Nf
    (/ a b))))

(safe-div 10 3)
; => 3.333...

(safe-div 10 0)
; => 0Nf
```

### Guard with try for File I/O

```lisp
;; safely load a CSV, return empty table on failure
(set data
  (try
    (.csv.read "data.csv")
    (fn [e]
      (println "failed to load:" e)
      (table [x] (list [])))))
; if file missing: prints error, returns empty table
```

### Validate Table Columns Before Querying

```lisp
;; check that required columns exist
(set validate-cols (fn [tbl required]
  (set have (key tbl))
  (map (fn [c]
    (if (nil? (find have c))
      (raise (format "missing column: {}" c))))
    required)))

;; use it before a query
(try
  (do
    (validate-cols trades ['sym 'price 'qty])
    (select {from: trades by: {sym: sym} total: (sum qty)}))
  (fn [e] (println "validation failed:" e)))
```

## 5. Error Recovery in Pipelines

When building data pipelines, errors in one stage should not always halt the entire computation.

### Errors in select/update

If a computed column expression fails inside `select`, the entire select produces an error. A select, an update, a delete or the count of a select over no rows gives the same `type`, `arity`, `name`, `rank` or `nyi` error as over rows (see [Queries over no rows](../queries/select.md#queries-over-no-rows)). Wrap the select in `try` to recover:

```lisp
(set trades (table [sym price qty]
  (list [AAPL GOOG MSFT]
        [150.5 2800.0 310.0]
        [100 50 75])))

;; safe query wrapper
(set safe-query (fn [q]
  (try q
    (fn [e]
      (println "query failed:" e)
      0Ni))))
```

### Processing Rows with Error Tolerance

```text
;; process each row, collecting errors separately
(set results
  (map (fn [row]
    (try
      (/ (get row revenue) (get row shares))
      (fn [e] 0Nf)))
    rows))
; failed rows get 0Nf, successful rows get the result
```

### Chaining try for Multi-Step Pipelines

```lisp
;; load -> transform -> aggregate, with recovery at each step
(set result
  (try
    (do
      (set raw (.csv.read "input.csv"))
      (set clean (select {from: raw where: (> price 0)}))
      (select {from: clean by: {sym: sym} p: (avg price)}))
    (fn [e]
      (println "pipeline failed:" e)
      0Ni)))
```

### Nested try for Granular Recovery

```lisp
;; inner try catches load failure, outer catches query failure
(try
  (do
    (set data
      (try
        (.csv.read "primary.csv")
        (fn [e]
          (println "primary failed, trying backup")
          (.csv.read "backup.csv"))))
    (select {from: data by: {sym: sym} total: (sum qty)}))
  (fn [e] (println "all attempts failed:" e)))
```

## 6. Quick Reference

| Pattern | Syntax | Behavior |
|---|---|---|
| Catch errors | `(try expr handler)` | On failure, calls handler with the raised value, or `{code msg}` for an engine error (`usage` for a bad call of a builtin, `trace` when raised inside a function, `remote` for a server's frames) |
| Raise error | `(raise value)` | Triggers error, value passed to nearest try handler |
| Test for null | `(nil? x)` | Returns `true` for any null form, `false` otherwise |
| Typed null int | `0Ni` | Propagates through arithmetic |
| Typed null float | `0Nf` | Propagates through arithmetic |
| Typed null date | `0Nd` | Propagates through date operations |
| Null in if | `(if 0Ni ...)` | All nulls are falsy |
| Default value | `(if (nil? x) d x)` | Substitute default for missing data |

## Next Steps

- [**Control Flow**](../language/control-flow.md) — if/do/fn and other control structures
- [**Data Types**](../data-types/index.md) — Full type reference including null representations
- [**Memory & Monitoring**](memory.md) — Understanding memory usage and GC
- [**Select Queries**](../queries/select.md) — Building queries with select/update
