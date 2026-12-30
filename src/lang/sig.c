/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#include "lang/sig.h"
#include "lang/env.h"
#include "table/sym.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* One line per builtin with a fixed argument list: the name, then each
 * argument as <name: type> in call order.  Types: int (an integer atom),
 * num (a number), vec (a vector), list (a vector or list), str, sym,
 * table, dict, fn (a function), any.  Where the order is not the usual
 * subject-first one, the line is what tells it.
 *
 * A builtin that runs other code (eval, try, load, the binding forms) is in
 * own_sigs below, not here: an error from the code it runs is not its own.
 *
 * Each entry also carries the builtin's one-line summary (#1737): what it
 * does, for .repl.signature and :h.  This file is the one source of it:
 * scripts/check-builtin-docs.py writes the Description cells of the
 * reference pages from it (make docs-gen), and CI fails when a page
 * differs.  A comment `docs: ...` after an entry is more text for the
 * builtin's row in docs/docs/reference/all-functions.md only, appended
 * after the summary; it is not compiled in. */
typedef struct { const char* name; const char* usage; const char* summary; } ray_sig_entry_t;

static const ray_sig_entry_t sigs[] = {
    /* arithmetic and comparison */
    {"+", "(+ <left: num, date, time, timestamp, timespan or dict> <right: the same kinds>)",
     "Addition"},
    {"-", "(- <left: num, date, time, timestamp, timespan or dict> <right: the same kinds>)",
     "Subtraction"},
    {"*", "(* <left: num, timespan or dict> <right: num, timespan or dict>)",
     "Multiplication"},
    {"/", "(/ <left: num, timespan or dict> <right: num or dict>)",
     "Float division (always returns f64)"},
    {"%", "(% <left: num or dict> <right: num or dict>)",
     "Modulo (remainder)"},
    {"div", "(div <left: num or dict> <right: num or dict>)",
     "Floor division, promoted type"},
    {"pow", "(pow <base: num> <exponent: num>)",
     "Power (x^y, returns f64; lowers in query expressions)"},
    {">", "(> <left: any> <right: a comparable value of the same kind>)",
     "Greater than"},
    {"<", "(< <left: any> <right: a comparable value of the same kind>)",
     "Less than"},
    {">=", "(>= <left: any> <right: a comparable value of the same kind>)",
     "Greater than or equal"},
    {"<=", "(<= <left: any> <right: a comparable value of the same kind>)",
     "Less than or equal"},
    {"==", "(== <left: any> <right: a value of the same kind>)",
     "Equal"},
    {"!=", "(!= <left: any> <right: a value of the same kind>)",
     "Not equal"},
    {"not", "(not <x: bool or num, atom or vector>)",
     "Logical NOT; element-wise over a BOOL, numeric or temporal vector (zero and null are not true)"},
    {"neg", "(neg <x: num, atom or vector>)",
     "Negate value"},
    {"floor", "(floor <x: num, atom or vector>)",
     "Floor (round down)"},
    {"ceil", "(ceil <x: num, atom or vector>)",
     "Ceiling (round up)"},
    {"abs", "(abs <x: num, atom or vector>)",
     "Absolute value"},
    {"sqrt", "(sqrt <x: num, atom or vector>)",
     "Square root (returns f64)"},
    {"log", "(log <x: num, atom or vector>)",
     "Natural logarithm"},
    {"exp", "(exp <x: num, atom or vector>)",
     "Exponential (e^x)"},
    {"sin", "(sin <x: num, atom or vector>)",
     "Sine, radians; returns f64"},
    {"asin", "(asin <x: num, atom or vector>)",
     "Arcsine, radians; out-of-domain values return `0Nf`"},
    {"cos", "(cos <x: num, atom or vector>)",
     "Cosine, radians; returns f64"},
    {"acos", "(acos <x: num, atom or vector>)",
     "Arccosine, radians; out-of-domain values return `0Nf`"},
    {"tan", "(tan <x: num, atom or vector>)",
     "Tangent, radians; returns f64"},
    {"atan", "(atan <x: num, atom or vector>)",
     "Arctangent, radians; returns f64"},
    {"reciprocal", "(reciprocal <x: num, atom or vector>)",
     "Reciprocal `1/x`; zero returns `0Nf`"},
    {"signum", "(signum <x: num, atom or vector>)",
     "Sign as i64: `-1`, `0`, or `1`; null stays null"},
    {"round", "(round <x: num, atom or vector>)",
     "Round to nearest integer"},
    /* aggregates over a vector */
    {"sum", "(sum <x: num, atom, vector or list>)",
     "Sum of all elements, or key-aligned sum over a nonempty list of dictionaries"},
    {"prod", "(prod <x: num, atom, vector or list>)",
     "Product of all non-null numeric elements; empty/all-null returns `1`"},
    {"avg", "(avg <x: num, atom, vector or list>)",
     "Arithmetic mean"},
    {"med", "(med <x: num, atom, vector or list>)",
     "Median value (returns f64); a vector of another type than numbers and temporals is a type error, empty or not"},
    {"min", "(min <x: vector, atom or list>) or (min <a: num> <b: num>)",
     "Reduce one vector, or choose the element-wise minimum of two values, in their promoted type (null lowest); f32 input answers f32"},
    {"max", "(max <x: vector, atom or list>) or (max <a: num> <b: num>)",
     "Reduce one vector, or choose the element-wise maximum of two values, in their promoted type (null lowest); f32 input answers f32"},
    {"var", "(var <x: num, atom, vector or list>)",
     "Sample variance; a vector of another type than numbers and temporals is a type error, empty or not"},
    {"var_pop", "(var_pop <x: num, atom, vector or list>)",
     "Population variance"},
    /* docs:  ([accuracy](../language/math.md#variance-and-standard-deviation-accuracy)) */
    {"dev", "(dev <x: num, atom, vector or list>)",
     "Population standard deviation; a vector of another type than numbers and temporals is a type error, empty or not"},
    {"stddev", "(stddev <x: num, atom, vector or list>)",
     "Sample standard deviation (Bessel-corrected; not an alias of `dev`); a vector of another type than numbers and temporals is a type error, empty or not"},
    {"mode", "(mode <x: atom, vector or list>)",
     "Most frequent non-null value; ties keep the first encountered value"},
    {"all", "(all <x: numeric or bool vector>)",
     "True if every non-null numeric element is truthy; empty/all-null returns `true`"},
    {"any", "(any <x: numeric or bool vector>)",
     "True if any non-null numeric element is truthy; empty/all-null returns `false`"},
    {"count", "(count <x: any collection>)",
     "Count of elements"},
    {"first", "(first <x: vector or list>)",
     "First element of a vector"},
    /* docs: . A direct call takes the element by position, nulls included, for every type: `(first [0Nl 1])` is `0Nl`. Inside `select … by:`, or as the aggregate of a keyless select output, nulls of a typed vector are skipped, `""` in a STR column and `'` in a SYM one, like `0Nl` in an I64 one (grouped `(first s)` over `["" "x"]` is `"x"`, a direct `(first ["" "x"])` is `""`; see [Nulls in a query](../language/math.md#first-last-nulls)), whether its argument is a column or computed (`(first (+ d 1))`, `(first (if c d 0Nd))`); a computed argument that reads no column, such as `(first (take X 4))`, stays positional; inside a helper's body called from a query the same holds for a value of the query's rows ([#1673](https://github.com/RayforceDB/rayforce/issues/1673)) */
    {"last", "(last <x: vector or list>)",
     "Last element of a vector"},
    /* docs: . A direct call takes the element by position, nulls included, for every type: `(at v (- (count v) 1))`. Inside `select … by:`, or as the aggregate of a keyless select output, nulls of a typed vector are skipped, `""` in a STR column and `'` in a SYM one, like `0Nl` in an I64 one (grouped `(last s)` over `["x" ""]` is `"x"`, a direct `(last ["x" ""])` is `""`; see [Nulls in a query](../language/math.md#first-last-nulls)), whether its argument is a column or computed (`(last (+ d 1))`, `(last (if c d 0Nd))`); a computed argument that reads no column, such as `(last (take X 4))`, stays positional; inside a helper's body called from a query the same holds for a value of the query's rows ([#1673](https://github.com/RayforceDB/rayforce/issues/1673)) */
    {"cov", "(cov <x: numeric vector> <y: numeric vector>)",
     "Population covariance over paired non-null numeric inputs"},
    {"scov", "(scov <x: numeric vector> <y: numeric vector>)",
     "Sample covariance over paired non-null numeric inputs"},
    {"pearson_corr", "(pearson_corr <x: numeric vector> <y: numeric vector>)",
     "Pearson correlation over paired non-null numeric inputs"},
    {"wavg", "(wavg <weights: numeric vector> <values: numeric vector>)",
     "Weighted average, `wsum / sum(weights)`; null for zero total weight"},
    {"wsum", "(wsum <weights: numeric vector or dict> <values: numeric vector or dict>)",
     "Weighted sum over paired vector entries or matching dictionary keys, skipping null pairs"},
    {"percentile", "(percentile <x: numeric vector> <p: num in 0..100>)",
     "Exact linear-interpolated percentile; probability is `0..100`"},
    {"quantile", "(quantile <x: numeric vector> <p: num in 0..1>)",
     "Exact linear-interpolated quantile; probability is `0.0..1.0`; a vector of another type than numbers and temporals is a type error, empty or not"},
    {".emb.cos-dist", "(.emb.cos-dist <a: numeric vector> <b: numeric vector>)",
     "Cosine distance between two vectors"},
    /* docs: ; a vector and a vector give an atom, a list of vectors and a vector give a vector */
    {".emb.tokens", "(.emb.tokens <model: model handle> <text: str or vector of str>)",
     "The token ids a model cuts a text into"},
    {".emb.l2-dist", "(.emb.l2-dist <a: numeric vector> <b: numeric vector>)",
     "Euclidean distance between two vectors"},
    {".emb.inner-prod", "(.emb.inner-prod <a: numeric vector> <b: numeric vector>)",
     "Inner product of two vectors"},
    {"mmu", "(mmu <a: numeric vector or list of rows> <b: numeric vector or list of rows>)",
     "Matrix product: matrix × matrix, matrix × vector, vector × matrix; two vectors give their dot product (an F64 atom)"},
    {"lsq", "(lsq <b: numeric vector or list of rows> <a: square matrix as a list of rows>)",
     "`(lsq b a)` is `b mmu inv a` for a square `a`; for an `a` with more columns than rows, the least-squares solution"},
    /* docs: ; a rank-deficient `a` raises `domain` */
    /* windows: the window comes first */
    {"mavg", "(mavg <window: int> <x: numeric vector>)",
     "Moving average over trailing N rows and non-null values"},
    {"mcount", "(mcount <window: int> <x: numeric vector>)",
     "Moving non-null count over trailing N rows"},
    {"mdev", "(mdev <window: int> <x: numeric vector>)",
     "Moving population standard deviation over trailing N rows and non-null values"},
    {"mmax", "(mmax <window: int> <x: numeric vector>)",
     "Moving maximum over trailing N rows; f32 input stays f32"},
    {"mmin", "(mmin <window: int> <x: numeric vector>)",
     "Moving minimum over trailing N rows; f32 input stays f32"},
    {"msum", "(msum <window: int> <x: numeric vector>)",
     "Moving sum over trailing N rows; nulls are skipped"},
    {"mvar", "(mvar <window: int> <x: numeric vector>)",
     "Moving population variance over trailing N rows and non-null values"},
    {"xrank", "(xrank <buckets: int> <x: numeric vector>)",
     "Assign N rank buckets (quantile ranking)"},
    {"lag", "(lag <x: vector> [<n: int>])",
     "Shift values one row back, or `n` rows (0 returns the input unchanged); the first rows are null/sentinel"},
    {"lead", "(lead <x: vector> [<n: int>])",
     "Shift values one row forward, or `n` rows (0 returns the input unchanged); the last rows are null/sentinel"},
    {"deltas", "(deltas <x: numeric vector>)",
     "Adjacent differences, of the type `-` gives: TIMESTAMP → TIMESPAN, TIME → TIMESPAN, DATE → I32 (days), TIMESPAN → TIMESPAN, other integers → I64, floats → F64; first row is null"},
    {"ratios", "(ratios <x: numeric vector>)",
     "Adjacent ratios as f64; first row is null"},
    {"fills", "(fills <x: vector>)",
     "Forward-fill nullable vectors, or every column of a table"},
    {"sums", "(sums <x: numeric vector>)",
     "Running sum; nulls are skipped"},
    {"avgs", "(avgs <x: numeric vector>)",
     "Running average over non-null values"},
    {"mins", "(mins <x: vector>)",
     "Running minimum; f32 input stays f32"},
    {"maxs", "(maxs <x: vector>)",
     "Running maximum; f32 input stays f32"},
    {"prds", "(prds <x: numeric vector>)",
     "Running product; nulls are skipped"},
    {"differ", "(differ <x: vector>)",
     "Boolean change flag versus previous row; first row is true"},
    /* sorting, ranking and sets */
    {"asc", "(asc <x: vector>)",
     "Sort ascending"},
    {"desc", "(desc <x: vector>)",
     "Sort descending"},
    {"iasc", "(iasc <x: vector>)",
     "Indices that would sort ascending (grade up)"},
    {"idesc", "(idesc <x: vector>)",
     "Indices that would sort descending (grade down)"},
    {"rank", "(rank <x: vector>)",
     "Rank of each element (0-based)"},
    {"distinct", "(distinct <x: vector or list>)",
     "Remove duplicates, keeping each value at its first occurrence"},
    /* docs: , in the order the values first appear, for every type, list cells included; a null is kept once; `-0.0` equals `0.0` in float vector cells, as between atoms */
    {"diverse", "(diverse <x: vector or list>)",
     "Check if all elements are unique (no duplicates)"},
    {"group", "(group <x: vector or list>)",
     "Group indices by value (returns dict)"},
    {"reverse", "(reverse <x: vector or list>)",
     "Reverse element order; a table reverses its rows (columns and types kept), a dictionary its entries (keys and values together)"},
    {"raze", "(raze <x: list of vectors>)",
     "Flatten a list of vectors into one vector"},
    /* docs: ; a list of string atoms that repeats shared strings beyond 1 GiB of extra data ([values that repeat their parts](../data-types/collections.md#values-that-repeat-their-parts)) fails with `limit` */
    {"where", "(where <mask: B8 vector>)",
     "Indices where boolean vector is true"},
    {"til", "(til <n: i64 atom>)",
     "Generate range [0..n)"},
    {"guid", "(guid <n: int>)",
     "Generate a vector of N v4 GUIDs, seeded from the OS (`(guid 0)` → `[]`)"},
    {"bin", "(bin <sorted: I64 vector> <value: i64 atom or I64 vector>)",
     "Binary search — left boundary (sorted input)"},
    {"binr", "(binr <sorted: I64 vector> <value: i64 atom or I64 vector>)",
     "Binary search — right boundary (sorted input)"},
    {"top", "(top <x: vector> <n: int>)",
     "Largest N elements (descending); a `LIST` of atoms of one numeric or temporal type as its vector"},
    {"bot", "(bot <x: vector> <n: int>)",
     "Smallest N elements (ascending); a `LIST` of atoms of one numeric or temporal type as its vector"},
    {"take", "(take <collection: vector, list, str, dict or table> <count: int, or a [start amount] range>)",
     "Take first N elements (negative N takes from end); past the length it cycles"},
    /* docs:  (`select … take:` stops at the table's length). A float or boolean count is a `type` error, as for `drop`. A parted table handle (`.db.parted.get`) is taken as its flat table: the same rows `(at table (til n))` returns, cycling past the row count. From a table without rows, a count fills each column, a `LIST` column beside others with nulls */
    {"drop", "(drop <collection: vector, list, str, dict or table> <count: int>)",
     "Drop first N elements (negative N drops from end)"},
    {"rotate", "(rotate <collection: vector, list, str, dict or table> <count: int>)",
     "Rotate left by N positions (negative rotates right)"},
    {"filter", "(filter <x: vector, list, str or table> <mask: B8 vector, one boolean per element of x>)",
     "Keep elements where boolean mask is true"},
    {"cut", "(cut <x: vector or list> <indices: sorted integer vector>)",
     "Split a collection at sorted 0-based indices"},
    {"within", "(within <x: vector or atom> <range: a [lo hi] vector>)",
     "Check which elements fall within an inclusive `[lo hi]` range: `(and (>= x lo) (<= x hi))`, for every pair of types the comparisons accept, nulls ranked as they rank them"},
    {"find", "(find <x: vector or list> <value>)",
     "Find index of first occurrence; a date, time or timestamp finds one of another of those types by its instant, as `==` meets them"},
    {"in", "(in <value: atom or vector> <set: vector or list>)",
     "Membership test; a string in a list is one whole value; a date, time or timestamp meets one of another of those types by its instant, as `==` does"},
    /* docs: . In a query, `in` and `not-in` with a LIST operand (a LIST column, or a LIST written as the subject, as `(list 1 "a")`, in a helper, a lambda or a `let` too) answer as the bare call over the whole columns, not row by row */
    {"not-in", "(not-in <value: atom or vector> <set: vector or list>)",
     "Negated membership test"},
    {"except", "(except <a: vector or list> <b: vector or list>)",
     "Elements of A not in B. Not a set: the duplicates of A are kept"},
    {"sect", "(sect <a: vector or list> <b: vector or list>)",
     "Elements of A that are also in B. Not a set: the duplicates of A are kept"},
    {"union", "(union <a: vector or list> <b: vector or list>)",
     "Set union: distinct elements of the left operand, then those of the right it lacks, in order of first appearance"},
    {"cross", "(cross <a: vector or list> <b: vector or list>)",
     "Cartesian product as pairs"},
    {"concat", "(concat <left: atom, vector, list, dict or table> <right: any two atoms, vectors or lists, but an atom and a vector only of the atom's type (a str and a STR vector join cell by cell); a dict with a dict; a table with a table that has each of its columns, of the same types>)",
     "Join two atoms, vectors or lists, mixed types giving a list"},
    /* docs: ; an atom joins a vector only of its own type, and a string joins each cell of a `STR` vector (`(concat "ab" ["c"])` → `["abc"]`, so `(concat "ab" [1 2])` is a `type` error); merge two dicts; append the rows of a table to a table that has each of its columns, of the same types (a parted table is refused: use `union-all`). The STR null `""` is empty text, in a direct call and on every query route: `(concat "" "a")` is `"a"`, and `(concat s "")` in a select keeps each cell of `s`. In a query two strings join row by row, while a symbol operand answers as the direct call ([#2051](https://github.com/RayforceDB/rayforce/issues/2051)), and two strings that read no row (literals, names holding them, pure calls on them) are the direct call's text ([#2679](https://github.com/RayforceDB/rayforce/issues/2679), [#2689](https://github.com/RayforceDB/rayforce/issues/2689), [#2694](https://github.com/RayforceDB/rayforce/issues/2694)); join names through strings, `(as 'SYM (concat (as 'STR y) "x"))` */
    {"fill", "(fill <replacement: atom> <x: vector>)",
     "Replace null values; the replacement is the first argument; f32 input stays f32"},
    /* docs: . A replacement of another numeric or temporal type is cast to the vector's type first, as `(as 'T r)` casts it, so the result is the vector's type whichever cell comes first: `(fill 3 [0Nf 1.5])` is `[3.0 1.5]`, `(fill 2.5 [0N 1])` is `[2 1]` (a float casts to an integer, DATE, TIME or TIMESTAMP toward zero, and to a TIMESPAN to the nearest nanosecond, half away from zero), and `(fill true [0N 1 2])` is `[1 1 2]`. A null atom follows the same rule: `(fill 2.5 0N)` is `2`, so a select projection that fills row by row answers as the vector does. A replacement `as` cannot cast to the vector's type (a DATE into a TIMESPAN vector or a TIMESPAN into a DATE, TIME or TIMESTAMP one; `as` casts a TIME or TIMESTAMP into a TIMESPAN), or one of another kind (a number with a GUID, symbol or string), gives the `LIST` of each cell, whichever comes first: `(fill 3 ["" "ab"])` is `(list 3 "ab")` */
    {"xbar", "(xbar <x: numeric or temporal vector> <bucket: non-zero num>)",
     "Round down to nearest multiple (bucketing); with a float operand it is `floor(x / b) * b` in a query as in a direct call, `(xbar 0.5 0.1)` → `0.5` ([#2744](https://github.com/RayforceDB/rayforce/issues/2744))"},
    {"rand", "(rand <count: i64 or i32 atom> <max: i64 or i32 atom, above 0>)",
     "N random integers, uniform from 0 up to, not including, `max` (any positive I64); **deterministic**: the same sequence in every process, on every platform"},
    {"at", "(at <collection: vector, list, str, dict or table> <index: int, an integer vector, or a dict key>)",
     "Index a collection; vector keys batch dictionary lookups. A typed vector indexed by an integer vector keeps its type: a null or out-of-range index gives the type's null (`false`/`0x00` for BOOL/U8)"},
    /* docs: . A string takes the same keys: an integer atom gives a one-character string, a collection of them a string, `(at "boom" [1 3])` is `"om"`, and an empty key of any type the empty string; any other key, a boolean or a date included, is the same `type` error as for a vector (`at: index must be an integer, got sym`), and an out-of-range, negative or null position on a string is a `domain` error */
    {"get", "(get <source: dict or table> <key: sym>)",
     "Lookup key in dict or column in table"},
    {"identical", "(identical <a: any> <b: any>)",
     "Whole-value equality: same type, shape and contents; returns one boolean"},
    /* conversion and inspection */
    {"as", "(as <type: sym, e.g. 'i64> <value: any>)",
     "Cast value to another type"},
    /* docs: ; `'LIST` boxes a typed vector into a generic `LIST` of atoms (in a query, the whole column on every route: `select`, `update`, each group of `by:`); a list of string atoms that repeats shared strings beyond 1 GiB of extra data ([values that repeat their parts](../data-types/collections.md#values-that-repeat-their-parts)) fails with `limit` */
    {"type", "(type <x: any>)",
     "Get the type name of a value; a function value answers `UNARY`, `BINARY`, `VARY` or `LAMBDA`"},
    {"nil?", "(nil? <x: any>)",
     "Test for null; element-wise over vectors and lists (a `B8` per element), the same in and out of queries"},
    {"key", "(key <x: dict or table>)",
     "Get column names (table) or keys (dict)"},
    {"value", "(value <x: dict or table>)",
     "Get column data (table) or values (dict)"},
    {"cols", "(cols <t: table>)",
     "Get table column names"},
    {"meta", "(meta <t: table>)",
     "Table metadata as a dict: its type and its column count"},
    {"fkeys", "(fkeys <t: table>)",
     "Inspect linked-column metadata as `column -> target table`"},
    {"ungroup", "(ungroup <t: grouped table>)",
     "Flatten a grouped table's nested list columns into one row per element"},
    {"row", "(row <t: table> <index: int>)",
     "Extract single row from table as dict"},
    {"dict", "(dict <keys: vector> <values: vector or list>)",
     "Create dictionary from evaluated keys and values vectors"},
    /* docs: . A value vector needs a value for every key (`length` otherwise); a list leaves the rest null, and values past the last key are dropped */
    {"remove", "(remove <target: dict or table> <key: dict key, or a symbol, symbol vector, or symbol list for tables>)",
     "Remove a dictionary key or table columns named by a symbol, symbol vector, or symbol list"},
    {"hconcat", "(hconcat <left: flat table> <right: flat table>)",
     "Combine two flat, equal-height tables side by side (horizontal concat)"},
    {"unify", "(unify <a: dict or table> <b: dict or table>)",
     "A two-element list of both values, as given (no merge, no type coercion)"},
    {"union-all", "(union-all <a: table> <b: table>)",
     "Concatenate two tables (all rows, no dedup). A parted operand (`.db.parted.get`) is read into memory first: the result is a plain table, and the partition key becomes a column"},
    {"table", "(table <names: sym vector> <columns: list of vectors>)",
     "Create table from column names and list of vectors"},
    /* docs: . A LIST of numeric atoms of one type keeps that type; mixed numeric atoms use the wider type (BOOL < U8 < I16 < I32 < I64 < F64); F32 atoms alone give F32, and F32 mixed with any other numeric type gives F64. Typed nulls stay null except in BOOL and U8 columns, which store false and zero respectively; a list of string atoms that repeats shared strings beyond 1 GiB of extra data ([values that repeat their parts](../data-types/collections.md#values-that-repeat-their-parts)) fails with `limit` */
    {"xasc", "(xasc <t: table> <columns: sym or sym vector>)",
     "Sort table ascending by column(s)"},
    {"xdesc", "(xdesc <t: table> <columns: sym or sym vector>)",
     "Sort table descending by column(s)"},
    {"xgroup", "(xgroup <t: table> <columns: sym or sym vector>)",
     "Group rows by column value(s), returning dict key -> table slice"},
    {"xkey", "(xkey <t: table> <columns: sym or sym vector>)",
     "Build a dict keyed by unique column value(s), with row dict values for remaining columns"},
    {"xcol", "(xcol <t: table> <names: sym vector of all columns, or {old: new} rename dict>)",
     "Rename table columns by full vector or {old: new} dict"},
    {"xcols", "(xcols <t: table> <columns: sym vector>)",
     "Project/reorder named columns"},
    {"split", "(split <text: str or sym> <delimiter: str>)",
     "Split string by delimiter into a list of strings; a string or symbol vector, or a list of string or symbol atoms, splits each element into its own list"},
    {"like", "(like <text: str, sym or a vector of them> <pattern: str with * and ?, or a str vector row by row>)",
     "Glob-style pattern match: `*` any run, `?` one character, `[abc]`, `[a-z]` or `[!abc]` a character class"},
    /* docs: . The pattern is a string atom, or a string column matched row by row (`(like t pat)`); a symbol or a number is a `type` error */
    {"str-find", "(str-find <text: str, sym or a vector of them> <pattern: str or sym>)",
     "First byte index of a literal substring (no wildcards; see `like`); `0Nl` when absent"},
    {"str-join", "(str-join <items: str or sym atom, vector or list> <delimiter: str or sym>)",
     "Join string/symbol atoms, vectors, or lists with a delimiter"},
    {"strlen", "(strlen <x: str or sym>)",
     "Length of each string. `\"\"` is the STR/SYM null: `strlen` maps it to a null length, `sum` and `avg` skip it, and the `avg` of an all-empty group is null"},
    {"sym-name", "(sym-name <ids: i64 atom or I64 vector>)",
     "Resolve integer sym IDs to symbols (passthrough for sym atoms)"},
    {"trunc", "(trunc <unit: sym, one of year quarter month week day hour minute second> <x: date, time or timestamp>)",
     "Floor a DATE, TIME or TIMESTAMP (atom or vector) to the start of the calendar or clock unit that holds it"},
    /* docs: : `'year` `'quarter` `'month` `'week` `'day` `'hour` `'minute` `'second`. The result has the type of the second argument */
    {"date", "(date <x: date, timestamp or 0>)",
     "Current date, or the date of a DATE or TIMESTAMP (atom or vector); answers a DATE"},
    /* docs: . `(date 0)`, the I64 atom 0, is the current local date; any other argument, `0i`, `0h`, `'local`, `'global` and a vector of zeros included, is a `type` error. The UTC date is `(date (.time.utc))` */
    {"time", "(time <x: time, timestamp or 0>)",
     "Current wall-clock time (millisecond resolution), or the time of day of a TIME or TIMESTAMP (atom or vector); answers a TIME"},
    /* docs: . `(time 0)`, the I64 atom 0, is the current local time; any other argument, `0i`, `0h`, `'local`, `'global` and a vector of zeros included, is a `type` error. The UTC time is `(time (.time.utc))` */
    {"yyyy", "(yyyy <x: date, time or timestamp>)",
     "Year of a date or timestamp"},
    {"mm", "(mm <x: date, time or timestamp>)",
     "Month (1 to 12) of a date or timestamp"},
    {"dd", "(dd <x: date, time or timestamp>)",
     "Day of the month (1 to 31) of a date or timestamp"},
    {"dow", "(dow <x: date, time or timestamp>)",
     "Day of the week (Monday 1 to Sunday 7) of a date or timestamp"},
    {"doy", "(doy <x: date, time or timestamp>)",
     "Day of the year (1 to 366) of a date or timestamp"},
    {"hh", "(hh <x: date, time or timestamp>)",
     "Hour (0 to 23) of a time or timestamp"},
    {"minute", "(minute <x: date, time or timestamp>)",
     "Minute (0 to 59) of a time or timestamp"},
    {"ss", "(ss <x: date, time or timestamp>)",
     "Second (0 to 59) of a time or timestamp"},
    {"parse", "(parse <source: str>)",
     "Parse a string into a Rayfall expression tree"},
    /* docs: . A source it cannot parse raises `parse` with the reason and the byte it stopped at: `parse: unterminated list (opened at byte 0): expected ')' at byte 4`. An empty source, or one of whitespace and comments only, is `parse: no expression: …` */
    {"read", "(read <path: str>)",
     "Read file contents as string, to EOF"},
    /* docs: . A failure raises `io` naming the operation, the path and the reason: `read "/x": No such file or directory`, `read "/d": is a directory` */
    {"read-bytes", "(read-bytes <path: str>)",
     "Read file contents as a `U8` byte vector, to EOF"},
    {"write", "(write <path: str> <content: str>)",
     "Write a string to a file"},
    {"write-bytes", "(write-bytes <path: str> <bytes: U8 vector>)",
     "Write a `U8` byte vector to a file"},
    {".os.setenv", "(.os.setenv <name: str> <value: str>)",
     "Set environment variable"},
    {"exit", "(exit <code: int>)",
     "Exit the process with status code"},
    {".sys.cmd", "(.sys.cmd <command: str>)",
     "Run a system command by name (`env`, `timeit`, `listen`), or else the string as a shell command, returning its exit code (128 + the signal number for a command a signal killed)"},
    {".sys.trust", "(.sys.trust <lambda: a lambda, the sym naming one, or a list of them>)",
     "Mark lambdas a restricted (`-U`) caller may run with the restriction lifted, isolated from the caller; returns its argument"},
    /* docs: . See [`.sys.trust`](../namespaces/sys.md#sys-trust) */
    {".log.replay", "(.log.replay <path: str>)",
     "Replay and return processed entries, **including** evaluation errors; warns and continues, no rollback"},
    {".log.replay_report", "(.log.replay_report <path: str>)",
     "Replay **once** and return I64 `entries` / `eval_errors` on a clean tail"},
    /* docs: ; terminal errors still raise and may leave an applied prefix. Not a previous-call status getter, fail-fast mode, or invariant/rollback guarantee */
    {".log.validate", "(.log.validate <path: str>)",
     "Scan a journal file; return `(chunks valid_bytes)`"},
    {".repl.complete", "(.repl.complete <prefix: str>)",
     "Sorted names (builtins, keywords, session bindings) that start with a prefix"},
    /* docs: . See [`.repl.complete`](../namespaces/repl.md#repl-complete) */
    {".repl.search", "(.repl.search <text: str>)",
     "Find public builtins by name, summary or usage"},
    /* docs: . See [`.repl.search`](../namespaces/repl.md#repl-search) */
    {".repl.signature", "(.repl.signature <name: sym>)",
     "How a named global is called: kind, calling convention, special form, lambda parameters, documented usage; calls nothing"},
    /* docs: . See [`.repl.signature`](../namespaces/repl.md#repl-signature) */
    {".repl.definition", "(.repl.definition <name: sym>)",
     "Where the function a named global holds was written: file, `(fn …)` span, text, and a digest of the loaded source"},
    /* docs: . See [`.repl.definition`](../namespaces/repl.md#repl-definition) */
    {".repl.inspect", "(.repl.inspect <path: sym or sym vector> [<opts: dict>])",
     "Kind, type and length of a named global or member path, with its dict member or table column names and types, read from headers only"},
    /* docs: . See [`.repl.inspect`](../namespaces/repl.md#repl-inspect) */
    {"ser", "(ser <x: any>)",
     "Serialize any value to binary format (byte vector)"},
    /* docs: ; a value nested deeper than 512 levels fails with `limit`, the depth `de` reads; a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit` */
    {"de", "(de <bytes: U8 vector>)",
     "Deserialize from binary format back to value; a list holding an error value (built in C, never in Rayfall, where a caught error is a dict) reads back as its first error"},
    /* docs: , see [A list holding an error value](../storage/ipc.md#a-list-holding-an-error-value) */
    {"raise", "(raise <message: str>)",
     "Throw an error with message"},
    {"dl-eval", "(dl-eval <program: dl-program>)",
     "Evaluate program to fixpoint (semi-naive iteration)"},
    {"dl-free", "(dl-free <program: dl-program>)",
     "Free a Datalog program; `true`, or `false` for one already freed"},
    {"dl-stratify", "(dl-stratify <program: dl-program>)",
     "Compute strata for the program (required before eval)"},
    {"dl-query", "(dl-query <program: dl-program> <relation: sym>)",
     "Query a derived or base relation by name"},
    {"dl-provenance", "(dl-provenance <program: dl-program> <relation: sym>)",
     "Reserved provenance hook; currently returns `domain: not available`"},
    {".graph.free", "(.graph.free <graph: graph handle>)",
     "Release a graph handle (idempotent)"},
    {".graph.info", "(.graph.info <graph: graph handle>)",
     "Dict of n_nodes / n_edges / sorted / has_weights"},
    {".idx.uses", "(.idx.uses <t: table>)",
     "Per-column count of index hits since the previous call; the first call arms the counter"},
    /* docs: . See [`.idx.uses`](../namespaces/idx.md#idx-uses) */
    {".attr.set", "(.attr.set <attribute: sym, one of sorted unique grouped parted> <x: vector>)",
     "Verify and stamp `sorted`, `unique`, `grouped` or `parted` on a vector; errors on a violation"},
    {".col.link", "(.col.link <target: sym naming a table> <v: integer vector>)",
     "Attach a foreign-key link from an int vector to a named table"},
    {".parquet.meta", "(.parquet.meta <path: nonempty str>)",
     "Column-chunk metadata table of a Parquet file"},
    /* docs: ; see [`.parquet.*`](../namespaces/parquet.md) */
    {".attr.get", "(.attr.get <x: vector>)",
     "Symbol vector of the attributes a vector holds (empty when none)"},
    {".attr.drop", "(.attr.drop <x: vector>)",
     "Remove all attributes from a vector"},
    {".col.link?", "(.col.link? <x: vector>)",
     "Test whether a value carries link metadata"},
    {".col.target", "(.col.target <x: vector>)",
     "Read back the link's target table name (or `null`)"},
    {".col.unlink", "(.col.unlink <x: vector>)",
     "Detach the link metadata, returning a plain int vector"},
    {".idx.bloom", "(.idx.bloom <x: vector>)",
     "Attach a Bloom filter"},
    {".idx.drop", "(.idx.drop <x: vector>)",
     "Detach whatever index the vector carries"},
    {".idx.has?", "(.idx.has? <x: vector>)",
     "True if the vector carries any index"},
    {".idx.hash", "(.idx.hash <x: vector>)",
     "Attach a hash-set index"},
    {".idx.sort", "(.idx.sort <x: vector>)",
     "Attach a sorted-permutation index"},
    {".idx.zone", "(.idx.zone <x: vector>)",
     "Attach a zone (min/max) index"},
    {".fs.list", "(.fs.list <path: str>)",
     "Sorted sym vector of directory entries"},
    {".fs.size", "(.fs.size <path: str>)",
     "File size in bytes"},
    {".os.getenv", "(.os.getenv <name: str>)",
     "Get environment variable value"},
    {"flip", "(flip <x: matrix, dict or table>)",
     "Transpose a matrix (rows of one type keep it, mixed rows widen to F64), turn a dict of columns into a table, or turn a table into a dict"},
    {"gram", "(gram <x: numeric vector or non-empty list of numeric rows>)",
     "`x mmu flip x` without forming the transpose; symmetric, computed on the upper triangle"},
    {"inv", "(inv <x: numeric vector or non-empty list of numeric rows>)",
     "Inverse of a square matrix"},
    /* docs: ; a singular matrix raises `domain` */
    {"norm", "(norm <x: numeric vector (f32, f64, i32 or i64), or a list of them>)",
     "Euclidean (L2) norm of a numeric vector, or of each vector in a list"},
    {"lower", "(lower <x: str or sym, atom or vector>)",
     "Lowercase string or symbol atoms/vectors"},
    {"upper", "(upper <x: str or sym, atom or vector>)",
     "Uppercase string or symbol atoms/vectors"},
    {"trim", "(trim <x: str or sym, atom or vector>)",
     "Strip leading/trailing whitespace"},
    {".emb.hnsw.free", "(.emb.hnsw.free <index: hnsw index handle>)",
     "Release an index early"},
    /* docs:  (indexes are reference-counted, so this is optional) */
    {".emb.hnsw.info", "(.emb.hnsw.info <index: hnsw index handle>)",
     "Dict describing an index"},
    /* docs: : `nrows`, `dim`, `metric`, `nlayers`, `M`, `efc` */
    {".emb.hnsw.get", "(.emb.hnsw.get <path: str>)",
     "Load an index from a directory"},
    {".emb.model.get", "(.emb.model.get <dir: str>)",
     "Open a text-embedding model from a directory"},
    {".emb.model.info", "(.emb.model.info <model: model handle>)",
     "Dict describing a model"},
    /* clock */
    {".time.sleep", "(.time.sleep <ms: int or timespan>)",
     "Block the calling thread for `ms` milliseconds (an integer) or a timespan; returns null"},
    /* docs: ; a REPL Ctrl-C, an IPC cancel, a server-side `kill -INT`, or the client of a sync request hanging up ends it with `cancel`; an async one runs its full time; a journal replay skips it; it stalls a server's other connections while it waits */
    /* fixed-argument builtins of the system namespaces */
    {".ipc.close", "(.ipc.close <handle: i32 or i64>)",
     "Close an IPC connection handle"},
    {".mc.unsub", "(.mc.unsub <topic: sym or str>)",
     "Remove the calling connection's subscription to a topic; null"},
    /* docs: ; an unknown topic is not an error */
    {".mc.pub", "(.mc.pub <topic: sym or str> <payload: any serializable value>)",
     "Publish a payload to every subscriber of a topic as an async `(upd topic seq payload)`; returns the sequence number, or `0` when the topic has no subscribers"},
    /* docs:  (nothing is sent and the sequence does not advance) */
    {".repl.connect", "(.repl.connect <address: str, \"host:port[:user:password]\">)",
     "Open an IPC session and route REPL input to it"},
    {".json.format", "(.json.format <x: any value but a function>)",
     "A value as JSON text (a table as an array of objects); in a query element-wise: one string per row of a column, on every route"},
    {".sys.listen", "(.sys.listen <port: int or str of digits, or address: str, \"HOST:PORT\" or \"[V6]:PORT\">)",
     "Bind an IPC listener on a TCP port (0: a free one the kernel picks); returns the listener id"},
    {".time.timer.del", "(.time.timer.del <id: i64>)",
     "Cancel a scheduled timer by id; returns null"},
    {".log.write", "(.log.write <expr: any serializable value>)",
     "Append a serialised expression to the open journal"},
};

/* Builtins that run other code (callbacks, expressions, queries) or take a
 * variable argument list.  An error that passes through them from the code
 * they run is not theirs, so their usage line is added only to a message
 * that starts with their own name (see own_message). */
static const ray_sig_entry_t own_sigs[] = {
    {"map", "(map <fn: fn> <x: vector or list>) or (map <fn: fn> <val: any> <x: vector or list>)",
     "`(map f v)` applies `f` to each element of `v`; `(map f val v)` calls `f(val, elem)` for each element, passing `val` whole each time"},
    /* docs:  (a collection `val` gives one row per element; same as `map-right`). Same-type atom results form a typed vector, otherwise a list. String results that repeat shared strings beyond 1 GiB of extra data ([values that repeat their parts](../data-types/collections.md#values-that-repeat-their-parts)) fail with `limit`. Exactly 2 or 3 arguments, else `domain` */
    {"pmap", "(pmap <fn: fn> <x: vector or list>) or (pmap <fn: fn> <val: any> <x: vector or list>)",
     "`map` with the calls run in parallel on the pool's workers when the function is proven pure and the calls are worth it; the same result, result types, error and 2 or 3 arguments as `map`"},
    /* docs: , else `domain`. No call is made twice: a failed call's error is the answer, not made again */
    {"map-left", "(map-left <fn: fn> <left: any> <right: any>)",
     "Map each element of the left over the whole right"},
    {"map-right", "(map-right <fn: fn> <left: any> <right: any>)",
     "Map the whole left over each element of the right"},
    {"apply", "(apply <fn: fn> <left: vector or list> <right: vector or list>)",
     "`(apply f a b)` calls `f` on the elements of two collections taken in step, `f(a_0, b_0)`, `f(a_1, b_1)`, ...; the result is as long as the shorter one"},
    /* docs: . Results are collected as `map`'s are. Two atoms call `f` once. Exactly 3 arguments, else `domain` */
    {"fold", "(fold <fn: fn> <init: any> <x: vector or list>) or (fold <fn: fn> <x: vector or list>)",
     "Reduce with a function, from an initial value or else the first element"},
    {"fold-left", "(fold-left <fn: fn> <init: any> <x: vector or list>) or (fold-left <fn: fn> <x: vector or list>)",
     "Left-associative fold"},
    {"fold-right", "(fold-right <fn: fn> <init: any> <x: vector or list>) or (fold-right <fn: fn> <x: vector or list>)",
     "Right-associative fold"},
    {"fold-while", "(fold-while <pred: fn> <fn: fn> <init: any> <x: vector or list>)",
     "Fold that stops when the accumulator fails pred"},
    {"converge", "(converge <fn: fn> <x: any>) or (converge <n-or-pred: int or fn> <fn: fn> <x: any>)",
     "Iterate fn from x until fixed point, for n steps, or while pred holds"},
    {"scan", "(scan <fn: fn> <init: any> <x: vector or list>) or (scan <fn: fn> <x: vector or list>)",
     "Running fold (all intermediate results)"},
    {"scan-left", "(scan-left <fn: fn> <init: any> <x: vector or list>) or (scan-left <fn: fn> <x: vector or list>)",
     "Left-to-right running fold"},
    {"scan-right", "(scan-right <fn: fn> <init: any> <x: vector or list>) or (scan-right <fn: fn> <x: vector or list>)",
     "Right-to-left running fold (returns a list)"},
    {"prior", "(prior <fn: fn> <x: vector or list>)",
     "Apply a binary fn to each element and its predecessor (first paired with itself)"},
    /* docs: . A comparison, or `+` `-` `*` over an `I16`/`I32`/`I64`/`F64` vector, returns a typed vector; any other fn returns a list */
    {"if", "(if <cond: bool or bool vector> <then> [<cond> <then> ...] [<else>])",
     "Conditional: (if c1 r1 c2 r2 ... else?) — first truthy condition wins"},
    /* docs: . A boolean-vector condition chooses per row between the two arms, as in a query: both arms are always evaluated (their side effects happen, and an arm that raises raises), arms are vectors of its length or atoms, a row that takes a function raises `type` (one no row takes leaves the other arm's answer), and a length-1 vector gives a 1-element vector. In a query the arms give one column: an arm written as a vector, of another length than the rows and not one value, raises `length` when a row takes it; numbers promote, a temporal beside a null keeps its type, two different temporal types (DATE, TIME, TIMESTAMP, TIMESPAN) or a temporal beside a number raise `type` ([control flow](../language/control-flow.md#conditionals-if)) */
    {"while", "(while <cond: bool> <body>...)",
     "Iterate while cond is truthy; returns null"},
    /* docs: . A vector condition is one truth value (non-empty is true); in a query, a vector as long as the rows (or the group) is true or false when every cell agrees and otherwise raises `nyi`, whatever computes it ([control flow](../language/control-flow.md#iteration-while)) */
    {"times", "(times <n: int> <body>...) or (times [<name: sym> <n: int>] <body>...)",
     "Run body exactly n times (count evaluated once); `(times [i n] ...)` binds `i` to 0..n-1, one per pass (at the top level a global, refused for a restricted caller); returns null"},
    {"fn", "(fn <params: sym vector> <body>...)",
     "Create lambda function"},
    {"quote", "(quote <x: any>)",
     "Return argument unevaluated; a bare name yields a literal symbol (`(quote x)` ≡ `'x`)"},
    {"return", "(return [<x: any>])",
     "Early return from the enclosing lambda; with no argument it returns null"},
    {"alter", "(alter <name: quoted sym> set <index: int or int vector, or a dict's key or keys> <value: any>) or (alter <name: quoted sym> concat <value: any>) or (alter <name: quoted sym of a list> remove <index: int or int vector>)",
     "Amend a named local or global binding and return its name"},
    /* docs: : `(alter 'name set idx val)` writes `val` at an index or index vector (an integer atom or an integer vector, as `at` takes; a float, boolean or symbol index is a `type` error) (for a dict, `idx` is a key or a vector of keys: an existing key is replaced, a missing one is added), `(alter 'name concat vals)` appends, `(alter 'name remove idx)` drops list items, by the same integer index rule. On a typed vector `val` must be of the vector's kind: a number into a numeric vector (converted to the vector's type), otherwise a value of the vector's own type, and a null of any type, or a value vector of nulls only, writes the vector's null; anything else, or a value vector whose length is not the index count, is a `type` error and the vector is unchanged. A SYM vector read from a table saved with a symbol file takes any symbol, held by that file or not; the write stays in memory and the file is not changed. The innermost visible local or parameter takes precedence over a global, through a literal `alter` head or a global alias of it; shared values retain copy-on-write isolation */
    {"modify", "(modify <target: table or dict> <col-or-key: sym, key, or key vector> <fn: fn> [<arg: any>])",
     "Apply fn (optionally with arg) to a table column or dict entry, returning a new table or dict"},
    /* docs: . For a dict with a key vector, `fn` is applied sequentially to each key with the same optional `arg`, so repeated keys see earlier updates (e.g., `(modify {a: 1 b: 2} [a b] + 10)` → `{a:11 b:12}`). Missing keys raise `domain` without mutating the original dict, and `fn` must accept evaluated values even for an empty key vector. An empty batch does not invoke the callback or check its arity. For a multi-column table, the callback must return a valid column with the same logical row count (`type` / `domain` otherwise) */
    {"pivot", "(pivot <t: table> <index: sym> <pivot: sym> <value: sym> <agg: fn>)",
     "Pivot table — reshape long to wide format"},
    {"insert", "(insert <target: a table, list or vector, or the quoted name of one> <value: row or values>) or (insert <target: list or vector, or the quoted name of one> <index: i64 atom or I64 vector> <value: any>) or (insert <target: parted table, or the quoted name of one> <partition-key: atom> <rows: list, table or dict>)",
     "Append rows, or grow a parted table's in-memory live tail with an explicit partition key"},
    /* docs: ; every column of the payload adds the same number of rows (`length` otherwise, and a named table keeps its value); a quoted target names the innermost visible local or parameter before a global, through a literal `insert` head or a global alias of it */
    {"upsert", "(upsert <target: flat table, or the quoted name of a global one> <key: sym, or i64 count of leading key columns> <row: dict, list or table>)",
     "Insert or update flat-table rows by key match (target, key, row); a null key matches a null-keyed row for every key type, and a key value the key column cannot hold is a `domain` error"},
    {"select", "(select <query: dict with from:, and optionally by:, where:, take:, and named columns>)",
     "Query table with optional filter, projection, grouping, and aggregation"},
    /* docs: . A `by:` key whose value is one atom, such as `(at [5 6] 0)`, `(if true 5 6)` or a name holding `5`, is the key of every row: the rows form one group, written bare or as a by-dict value ([#2149](https://github.com/RayforceDB/rayforce/issues/2149)) . Under `by:`, an output whose groups each give an atom of one type is a column of that type, decided from the values whatever expression gives them, `(+ 3 4)` or a name holding 7 as `7`; over no group a computed output stays an empty LIST ([#2163](https://github.com/RayforceDB/rayforce/issues/2163)) */
    {"update", "(update <query: dict with from:, and optionally by:, where:, and named columns>)",
     "Add or modify columns: `{from: 't …}` updates the named table in place, `{from: t …}` returns a new table"},
    {"window", "(window <query: dict with from:, part:, asc:, desc:, frame: and funcs:>)",
     "Partitioned window query"},
    /* docs: . `frame:` is `'whole`, `'running`, or a positive trailing row count. The result keeps every input column and adds the `funcs:` outputs; an output named like an input column or another output is a `domain` error. `first` and `last` give the frame's first or last row, a null included, in the value column's type; `min` and `max` skip nulls and keep the value column's type too, ordering SYM and STR by text and GUID by bytes, as `min` and `max` do outside a window. `asc:` and `desc:` name the sort columns in the order written: `asc:` sorts ascending, `desc:` descending. `(lag col)` and `(lead col)` give the value one row back or ahead in the partition's order, `(lag col n)` and `(lead col n)` the value `n` rows away (0 returns the column unchanged), in the value column's type and null where the partition has no such row; `n` is evaluated once, as the direct call's argument is, and a count that reads a column of the table is a `domain` error; `frame:` does not bear on them. The `part:` keys group rows as `select`'s `by:` does: a float `-0.0` is the key `0.0` ([#2170](https://github.com/RayforceDB/rayforce/issues/2170)), every null or NaN float is one key, and two GUIDs are one key when their bytes are ([#2169](https://github.com/RayforceDB/rayforce/issues/2169)). `(rank col)` is the builtin `rank` over each partition's rows, read in the partition's order: a row's 0-based place in the ascending order of `col` within its partition; `frame:` does not bear on it */
    {"inner-join", "(inner-join <keys: sym vector> <left: table> <right: table>)",
     "Inner join — only matching rows from both sides"},
    {"left-join", "(left-join <keys: sym vector> <left: table> <right: table>)",
     "Left join — all left rows, unmatched filled with null. Keys are a symbol list"},
    {"full-join", "(full-join <keys: sym vector> <left: table> <right: table>)",
     "Full outer join — all rows from both sides, unmatched columns filled with null"},
    {"anti-join", "(anti-join <keys: sym vector> <left: table> <right: table>)",
     "Anti-semi-join — left rows with no right match"},
    {"semi-mask", "(semi-mask <keys: sym vector> <left: table> <right: table>)",
     "Boolean vector over left rows — true where the row has a right match"},
    {"anti-mask", "(anti-mask <keys: sym vector> <left: table> <right: table>)",
     "Boolean vector over left rows — true where the row has no right match"},
    {"asof-join", "(asof-join <keys: sym vector, the last one the time key> <left: table> <right: table>)",
     "As-of join — match most recent preceding value. Keys come first, last key is the time key"},
    {"window-join", "(window-join <keys: sym vector, the last one the time key> <intervals> <left: table> <right: table> <aggs: dict>)",
     "Window join — `[eq-keys... time-key]`, intervals, left, right, agg dict"},
    {"window-join1", "(window-join1 <keys: sym vector, the last one the time key> <intervals> <left: table> <right: table> <aggs: dict>)",
     "Window join variant (strict window, no prevailing quote)"},
    {".db.parted.get", "(.db.parted.get <root: str> <table: sym>)",
     "Load partitioned table from root directory"},
    {".db.parted.tables", "(.db.parted.tables <root: str>)",
     "List table names under a parted root (from the most recent partition)"},
    {".db.parted.fill", "(.db.parted.fill <root: str>)",
     "Backfill missing tables across a parted db's partitions"},
    {".db.parted.append", "(.db.parted.append <root: str> <table: sym> <key: atom> <rows: table> [<options>])",
     "Append a table's rows to one partition of a parted table on disk"},
    /* docs: ; the key is the last partition's (it grows) or later (a new partition); `rows` has the physical columns, no virtual key; optional `{index: bool, durable: bool}`; a table already mounted keeps its rows until the next `.db.parted.get` */
    {".db.splayed.get", "(.db.splayed.get <dir: str> [<options>])",
     "Load splayed table from a directory"},
    {".db.splayed.set", "(.db.splayed.set <dir: str> <table: table> [<options>...])",
     "Save table as splayed columns to a directory"},
    /* docs: ; optional `{compress: bool, symfile: 'shared/'column, index: bool, durable: bool}`; `{durable: false}` skips the fsyncs; a parted table is written a segment at a time */
    {".db.splayed.append", "(.db.splayed.append <dir: str> <table: table> [<sym: str>] [<options>])",
     "Append a table's rows to a splayed table on disk without loading it"},
    /* docs: ; the table has the target's column names and types; optional symbol-file path and `{index: bool, durable: bool}`; no table there: written as by `.db.splayed.set` */
    {".csv.splayed", "(.csv.splayed [<options: dict of strict, compress>] [[<names: sym vector>] <types: sym vector>] <source: str path> <target: str dir>)",
     "Stream a CSV directly into a splayed on-disk table; return it loaded"},
    {".csv.parted", "(.csv.parted [<options: dict of strict, compress>] [[<names: sym vector>] <types: sym vector>] <source: str path> [<rows-per-partition: int>] <root: str dir> <table: sym>)",
     "Stream a CSV directly into a partitioned table under a db root"},
    {".parquet.read", "(.parquet.read [<columns>] <path: nonempty str>)",
     "Read a Parquet file into a table; optional projection or options before the path"},
    {".parquet.scan", "(.parquet.scan [<options>] <path: nonempty str>)",
     "Reusable lazy `select` source over a Parquet file; optional options before the path"},
    {".parquet.splayed", "(.parquet.splayed [<types>] <path: nonempty str> <dir: str>)",
     "Import a Parquet file as a splayed table; returns the row count; optional `{types: [...] strict: bool compress: bool symfile: 'column/'shared reproducible: bool}`"},
    {".parquet.parted", "(.parquet.parted [<types>] <paths: nonempty str, or a list of them> <root: str> <table: sym>)",
     "Import Parquet files into a partitioned table under a root; returns the row count; optional `{types: [...] rows: n strict: bool compress: bool reproducible: bool}`"},
    {".parquet.each", "(.parquet.each [<columns>] <path: nonempty str> <callback: fn>)",
     "Deliver a Parquet file to a callback in chunks; returns the number of rows delivered"},
    {".parquet.write", "(.parquet.write <t: table> <path: nonempty str> [<options>])",
     "Write an I64/F64/STR table to an uncompressed Parquet file; returns the row count; optional `{rows: n page: n}`"},
    {"let", "(let <name: sym> <value: any>)",
     "Bind value to local variable (lexical scope); at the top level it binds a global, refused for a restricted caller"},
    /* docs: . Returns the value it binds, as `set` does: sent through `.ipc.send`, that value is the reply (see [Remote assignments](../namespaces/ipc.md#remote-assignments)) */
    {"set", "(set <name: sym> <value: any>)",
     "Bind value to global variable"},
    /* docs: . Returns the value it binds, so a large value assigned through `.ipc.send` comes back whole as the reply: `(.ipc.send h "(do (set x expr) null)")` assigns it and replies `null` (see [Remote assignments](../namespaces/ipc.md#remote-assignments)) */
    {"try", "(try <expr> <handler: fn of the error, or a fallback value>)",
     "Error handling: (try expr handler-fn-or-fallback-value); the handler gets the raised value, or `{code msg}` for an engine error (`usage` when it is about a builtin's call, `trace`, its frames, when it was raised inside a function, `remote`, the frames of a server it came back from)"},
    {"eval", "(eval <expr: a parsed expression>)",
     "Evaluate a parsed Rayfall expression"},
    {"load", "(load <path: str>)",
     "Load and evaluate a Rayfall script file and answer its last value, or its export dict when the file contains top-level `(export ...)` forms. A relative path is tried against the working directory, then below `RAYFORCE_HOME` when set, then below each directory of `RAYFORCE_PATH` in order (`:`-separated, `;` on Windows; empty entries skipped); the first that exists is evaluated, and a failure other than a missing file stops the search; absolute paths are used as given; a failure names the paths tried, in order, counting those past the message's 255 bytes as `and N more`"},
    {"require", "(require <path: str>)",
     "Load a Rayfall script once: the file is found as `load` finds it, evaluated the first time, and every later `require` of the same file (by its real path, so a relative or absolute name or a symlink is one file) answers the first call's value (its export dict for a library file with top-level `(export ...)`) without evaluating it again; a failed evaluation is not kept, so the next call evaluates the file again; a file required again while it is being evaluated is a `domain` error `require: circular` naming it"},
    {"export", "(export <spec: sym vector or {public: local} dict>...)",
     "Declare public exports of a loaded library file; top-level lets stay private and the file returns an export dict"},
    {"rc", "(rc <x: any>)",
     "Get reference count of an object"},
    {".mem.objsize", "(.mem.objsize <x: any>)",
     "Logical bytes retained by an object graph; shared children count once"},
    {"resolve", "(resolve <name: sym> ...)",
     "Resolve a symbol in the current scope"},
    {"rule", "(rule <head: (name ?var ...)> <body: clause>...)",
     "Define a Datalog rule (head + body clauses)"},
    {"env", "(env <ignored: any, usually 0>)",
     "List all global environment bindings"},
    {".csv.read", "(.csv.read [<options: dict of strict>] [[<names: sym vector>] <types: sym vector>] <path: str>)",
     "Load CSV file into table (mmap, parallel parse)"},
    {".csv.write", "(.csv.write <t: table> <path: str>)",
     "Write table to CSV file"},
    {"read-value", "(read-value <text: str> [<limits: dict>])",
     "Reads one value from data text without evaluating anything; an optional dict overrides the limits"},
    /* docs: . See [Reading Data Text](../language/read-value.md) */
    {"read-limits", "(read-limits)",
     "The default limits of `read-value`, as a dict"},
    {"format", "(format <template: str, each % marks a value> <value: any>...)",
     "Format value to string (% as placeholder)"},
    /* docs: ; a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit`; in a query element-wise: one string per row of a column, on every route */
    {"delete", "(delete <query: dict with from: and where:>)",
     "Remove the rows a predicate matches: `{from: 't where: p}` removes them in place, `{from: t where: p}` returns a new table. Both clauses are required"},
    {"del", "(del <name: quoted sym or dotted path>)",
     "Unbind one variable or dotted-path leaf and return `0`; deleting the last leaf of a dotted path removes the intermediate dicts too. Extra arguments raise `arity`"},
    {".emb.hnsw.set", "(.emb.hnsw.set <path: str> <index: hnsw index handle>)",
     "Persist an index to a directory"},
    {".ipc.post", "(.ipc.post <handle: i32 or i64> <message: any serializable value>)",
     "Send a message asynchronously (fire-and-forget); return the null object"},
    {".ipc.open", "(.ipc.open <address: str, \"host:port[:user:password]\"> [<timeout-ms: int, or options: dict of timeout, compress, keepalive, transport>])",
     "Open a connection to host:port (optional connect timeout in ms, or an options dict with `timeout`, `compress`, `keepalive`, `transport`), returns handle"},
    {".ipc.handle", "(.ipc.handle [<handle: i32 or i64>])",
     "Current connection handle inside any `.ipc.on.*` hook or `.ipc.send.cb` callback, `-1` outside"},
    /* docs: ; given a live connection handle, that connection's view (`inbound`, `transport`, `limit_bytes`, `limit_frames`, `queued_bytes`, `queued_frames`, `hwm_bytes`) */
    {".ipc.handles", "(.ipc.handles)",
     "Every open IPC connection of this process as a table, one row per connection in handle order: the columns of `(.ipc.handle h)` and `opened`, when it was accepted or opened. Allowed under `-U`"},
    {".ipc.auto_journal_eval", "(.ipc.auto_journal_eval)",
     "`true` while evaluating inside an auto-journaled IPC request (the request itself is the journal entry and `.log.write` refuses), `false` otherwise"},
    {".ipc.txlimit", "(.ipc.txlimit [<bytes: int> [<frames: int>]]) or (.ipc.txlimit <handle: int> <bytes: int> <frames: int>)",
     "Transmit backlog policy: `()` reads the process default, `(bytes [frames])` sets it, `(h bytes frames)` overrides one connection"},
    /* docs: ; a frame that would exceed a connection's limit is refused and a multicast subscriber is dropped and closed */
    {".ipc.transport", "(.ipc.transport [<policy: sym, 'auto, 'tcp, 'shm or 'rdma>])",
     "Read or set the transport policy, `'auto`, `'tcp`, `'shm` or `'rdma`: what this process offers as a server and asks for as a client"},
    {".ipc.defer", "(.ipc.defer [<timeout-ms: int>])",
     "Inside `.ipc.on.sync`, defer the reply to the sync request being handled: returns its token, the hook's value is not sent, and once the hook returns reads on its connection pause until `.ipc.reply` or `.ipc.reply.err` answers the token, or a `limit` error is sent at the timeout (default 30000 ms, at most 86400000)"},
    {".ipc.reply", "(.ipc.reply <token: i64> <value>)",
     "Complete deferred request `token` with `value`; returns `true`. If an earlier reply is pending, transmission and read resumption wait for it"},
    {".ipc.reply.err", "(.ipc.reply.err <token: i64> <message: str>)",
     "Complete deferred request `token` with an error carrying `message`; returns `true`. If an earlier reply is pending, transmission and read resumption wait for it"},
    {".ipc.deferred", "(.ipc.deferred)",
     "How many deferred sync requests are outstanding on the calling thread (its poll loop). Allowed under `-U`"},
    {".ipc.rxtime", "(.ipc.rxtime [<on: i64, 0 or 1>])",
     "Read or set receive timing (Linux, plain TCP, off by default): inbound requests carry the kernel's receive time of their final byte, read by `.ipc.arrived` and `.sys.querylog.timing`; returns the setting in force"},
    {".ipc.hangup", "(.ipc.hangup [<on: i64, 0 or 1>])",
     "Read or set whether a sync request whose client hung up (closed, reset or half-closed its connection) stops at its next checkpoint with a cancel error (off by default); returns the setting in force"},
    {".ipc.arrived", "(.ipc.arrived)",
     "When the IPC request being served arrived, as a timestamp (the kernel's receive time of its final byte, with `.ipc.rxtime` on); null outside a request or when not known"},
    {".mc.sub", "(.mc.sub <topic: sym or str> [<filter: null>])",
     "Subscribe the calling connection to a multicast topic (symbol or string); the filter argument must be null. Returns the sequence number the next publication will carry"},
    /* docs: . A non-null filter raises `nyi`. See [Multicast topics](../storage/ipc.md#multicast) */
    {".mc.stats", "(.mc.stats)",
     "Multicast counters as a dict: `topics`, `subscriptions`, `published`, `delivered`, `dropped`, `framed`, `tx_limit_bytes`, `tx_limit_frames`, `tx_hwm_bytes`"},
    {".repl.disconnect", "(.repl.disconnect)",
     "Detach and close the active remote session"},
    {".json.parse", "(.json.parse <text: str or str vector> [<limits: dict>])",
     "JSON text to a value (object to dict with string keys, array to a vector or list); element-wise over a string vector; strict, the limits of `read-value`"},
    /* docs: . See [`.json.*`](../namespaces/json.md) */
    {".json.get", "(.json.get <text: str or str vector> <path: str or sym, dotted, or a str or sym vector of paths> [<type: sym, 'STR, 'I64 or 'F64>] [<limits: dict>])",
     "One field of each JSON document by a dotted path (or one path per row), without building the rest"},
    /* docs: ; an optional type (`'STR`, `'I64`, `'F64`) makes it always that type, null where the field is absent or another kind; optional limits */
    {".sys.exec", "(.sys.exec <command: str> [<mode: sym, 'out>])",
     "Execute a shell command; exit code, or `{code, out}` with `'out`"},
    {".time.timer.set", "(.time.timer.set <ms: i64> <num: i64, 0 for ever> <fn: lambda of one argument>)",
     "Schedule callback every `ms`, `num` times (0 = forever); returns id"},
    {".log.open", "(.log.open <mode: sym, 'async or 'sync> <base: str>)",
     "Open a journal in async or sync mode"},
    {".log.close", "(.log.close)",
     "Flush and close the active journal"},
    {".log.roll", "(.log.roll)",
     "Close the active segment and start a new one"},
    {".log.snapshot", "(.log.snapshot)",
     "Write a snapshot of current state and roll to a fresh segment"},
    {".log.sync", "(.log.sync)",
     "`fsync` the journal"},
    {".log.posts", "(.log.posts [<on: i64, 0 or 1>])",
     "Read (no argument) or set (`0`/`1`) whether an open journal also records async requests; off by default, `--log-posts N` at startup; returns the state as `i64`"},
    {".log.purge", "(.log.purge)",
     "Close the active journal and delete all its files"},
    {".log.status", "(.log.status)",
     "Journal state as a dict of seven fields"},
    /* docs: : `open` (handle present), `opened_ok` (a journal was opened successfully at least once), `path`, `mode` (`sync`/`async`; both null if never opened successfully), `bytes` (nullable: null if the size probe failed), `auto` (inside an auto-journaled request), `posts` (async requests are journaled too); raises only on allocation/intern failure */
    {".sys.prof", "(.sys.prof)",
     "Last profiled query's per-step statistics as a table (opt-in via `:t`)"},
    {".sys.profile", "(.sys.profile)",
     "Per-call-site profile of Rayfall code as a table (opt-in via `.sys.profile.enable`)"},
    {".sys.querylog", "(.sys.querylog [<from: i64, a seq>])",
     "Ambient per-query statistics ring as a table (opt-in via `-Q` / `.sys.querylog.enable`); a `seq` column numbers every logged query from 1, and `(.sys.querylog n)` answers only the rows with `seq >= n`"},
    {".sys.querylog.stats", "(.sys.querylog.stats)",
     "The query-statistics ring's counters: `next` seq, rows `dropped` by the wrap, `capacity`"},
    {".sys.querylog.timing", "(.sys.querylog.timing [<from: i64, a seq>])",
     "Receive timing of the rows `(.sys.querylog from)` answers, as a table keyed by `seq`: `arrived` (timestamp) and `queued-ms` (wait before the server took the request up), null where not known (see `.ipc.rxtime`)"},
    {".sys.querylog.refusals", "(.sys.querylog.refusals [<from: i64, a seq>])",
     "Refusals of the rows `(.sys.querylog from)` answers, as a table keyed by `seq`: `refused`, the `access` errors the request made while restricted (`-U`), counted whether or not a `try` caught them, 0 for none"},
    {".graph.build", "(.graph.build <edges: table> <src: sym> <dst: sym> [<weight: sym>])",
     "Build a graph handle from an edge table"},
    {".graph.pagerank", "(.graph.pagerank <graph: graph handle> [<iterations: int>] [<damping: f64>])",
     "Iterative PageRank scores"},
    {".graph.connected", "(.graph.connected <graph: graph handle>)",
     "Connected components via label propagation"},
    {".graph.degree", "(.graph.degree <graph: graph handle>)",
     "In/out/total degree per node"},
    {".graph.topsort", "(.graph.topsort <graph: graph handle>)",
     "Topological sort (Kahn)"},
    {".graph.cluster", "(.graph.cluster <graph: graph handle>)",
     "Local clustering coefficient per node"},
    {".graph.mst", "(.graph.mst <graph: graph handle>)",
     "Minimum spanning tree (Kruskal)"},
    {".graph.louvain", "(.graph.louvain <graph: graph handle> [<max-iter: int>])",
     "Louvain modularity-based community detection"},
    {".graph.dijkstra", "(.graph.dijkstra <graph: graph handle> <src: int> [<dst: int>] [<max-depth: int>])",
     "Weighted shortest paths from a source (optionally to a target)"},
    {".graph.dfs", "(.graph.dfs <graph: graph handle> <src: int> [<max-depth: int>])",
     "Depth-first traversal from a seed node"},
    {".graph.betweenness", "(.graph.betweenness <graph: graph handle> [<sample: int>])",
     "Brandes betweenness centrality (exact or sampled)"},
    {".graph.closeness", "(.graph.closeness <graph: graph handle> [<sample: int>])",
     "Closeness centrality (exact or sampled)"},
    {".graph.random-walk", "(.graph.random-walk <graph: graph handle> <src: int> [<walk-len: int>])",
     "Uniform random walk from a seed node"},
    {".graph.k-shortest", "(.graph.k-shortest <graph: graph handle> <src: int> <dst: int> <k: int>)",
     "Yen's k shortest weighted paths between two nodes"},
    {".graph.shortest-path", "(.graph.shortest-path <graph: graph handle> <src: int> <dst: int> [<max-depth: int>])",
     "BFS shortest path between two nodes"},
    {".graph.expand", "(.graph.expand <graph: graph handle> <src: int> [<direction: int, 0 forward, 1 reverse or 2 both>])",
     "1-hop neighbour expansion from a seed node"},
    {".graph.var-expand", "(.graph.var-expand <graph: graph handle> <src: int> <min-depth: int> <max-depth: int> [<direction: int, 0 forward, 1 reverse or 2 both>])",
     "BFS variable-depth expansion; one (start, end, depth) row per node reached"},
    {".idx.info", "(.idx.info <col: vector>) or (.idx.info <t: table> <column: sym>)",
     "Dict describing the attached index, or a table column's format"},
    {".emb.hnsw.build", "(.emb.hnsw.build <col: list of numeric vectors> [<metric>] [<M: int>] [<ef_c: int>])",
     "Build an HNSW index over an embedding column"},
    {".emb.encode", "(.emb.encode <model: model handle> <text: str or vector of str> [<max-tokens: int>])",
     "The vector of a text, or of each of many"},
    {".emb.knn", "(.emb.knn <col: list of numeric vectors> <query: numeric vector> <k: int> [<metric>])",
     "Exact k nearest neighbours by brute force"},
    {".emb.ann", "(.emb.ann <index: hnsw index handle> <query: numeric vector> <k: int> [<ef_s: int>])",
     "Approximate k nearest neighbours through an HNSW index"},
    {"replace", "(replace <text: str or sym> <from: str or sym> <to: str or sym>)",
     "Replace all occurrences of a string/symbol atom. An empty `to` deletes each match; an empty `from` matches nothing and returns the input"},
    {"substr", "(substr <text: str or sym> <start: number, or I64/I32/F64 vector> <length: number, or I64/I32/F64 vector>)",
     "Substring by 1-based start and length; 0 clamps to start"},
    {".mem.ts", "(.mem.ts <expr>)",
     "Evaluate once and return result, time, allocation, peak-memory, result-size, and worker statistics as a dict"},
    {".sys.args", "(.sys.args)",
     "Application arguments as a typed dict; `user` subdict holds post-`--` args"},
    {".sys.build", "(.sys.build)",
     "Build metadata dict with `version` + `build-date`"},
    {".sys.info", "(.sys.info)",
     "Host and process info (cores, page size, total memory, workers, pid, hostname)"},
    {".sys.mem", "(.sys.mem)",
     "Memory allocator statistics (alloc / peak / slab hits)"},
    {".sys.listeners", "(.sys.listeners)",
     "The process's TCP listeners as a table: `id`, the `host` address and the `port` each is bound to. Refused under `-U`, as `.sys.listen` is"},
    {".sys.env", "(.sys.env)",
     "Number of global bindings (the REPL's `:env` lists them)"},
    {".sys.gc", "(.sys.gc [<mode: i64, 0 or 1>])",
     "Trigger GC / heap flush, returns `0`; mode `1` also releases free pages now, best effort"},
    {".sys.join.par.min", "(.sys.join.par.min [<rows: i64>])",
     "Read or set the probe-side rows from which a hash join's probe goes parallel; returns the value in effect"},
    {".sys.timeit", "(.sys.timeit [<on: i64, 0 or 1>])",
     "Toggle / set the per-expression profiler"},
    {".sys.profile.enable", "(.sys.profile.enable [<on: i64, 0 or 1>])",
     "Toggle the call profiler; returns new state"},
    {".sys.profile.reset", "(.sys.profile.reset)",
     "Drop the call profiler's rows"},
    {".sys.querylog.enable", "(.sys.querylog.enable [<on: i64, 0 or 1>])",
     "Toggle query-statistics logging; returns new state"},
    {".time.mono", "(.time.mono)",
     "Monotonic clock in milliseconds from a platform-defined epoch, for intervals and timer deadlines"},
    {".time.utc", "(.time.utc)",
     "Current wall-clock timestamp in UTC, at the system clock's full resolution (nanoseconds on Linux)"},
    {".time.local", "(.time.local)",
     "Current wall-clock timestamp in local time (a timestamp carries no zone), at the system clock's full resolution"},
    {".time.tz.local", "(.time.tz.local <zone: sym, an IANA name> <x: timestamp>)",
     "A UTC timestamp on a time zone's wall clock, as a timestamp"},
    {".time.tz.offset", "(.time.tz.offset <zone: sym, an IANA name> <x: timestamp>)",
     "A time zone's offset from UTC at a timestamp, as a timespan"},
    {".time.tz.utc", "(.time.tz.utc <zone: sym, an IANA name> <choice: sym, earlier or later> <wall: timestamp>)",
     "The UTC timestamp at which a time zone's wall clock read `wall`; `'earlier` or `'later` picks between the two candidates of a repeated or skipped hour"},
    {".time.tz.version", "(.time.tz.version)",
     "Release of the IANA time zone database built in"},
    {"datoms", "(datoms)",
     "Create an empty EAV table"},
    {"assert-fact", "(assert-fact <db: datoms table> <entity> <attr: sym> <value>)",
     "Append a triple (e, a, v) to the EAV table"},
    {"retract-fact", "(retract-fact <db: datoms table> <entity> <attr: sym> <value>)",
     "Remove a triple from the EAV table"},
    {"scan-eav", "(scan-eav <db: datoms table> <attr: sym>) or (scan-eav <db: datoms table> <entity: i64> <attr: sym>)",
     "Query EAV by attribute, returns (e, v) table; with an entity before the attribute, returns that entity's value"},
    {"pull", "(pull <db: datoms table> <entity> [<attrs: sym vector>])",
     "Entity-centric retrieval — returns all attributes as dict"},
    {"dl-program", "(dl-program)",
     "Create an empty Datalog program"},
    {"dl-add-edb", "(dl-add-edb <program: dl-program> <name: sym> <table: table> <arity: int>)",
     "Register a base relation (table + arity)"},
    {"query", "(query <db: datoms table> (find <vars>...) (where <clauses>...) [(rules ...)])",
     "Compile and execute a Datalog query against EAV store"},
    {"repr", "(repr <x: any> [<max-bytes: int>])",
     "`(repr v)` writes `v` as Rayfall text that reads back to the same value"},
    /* docs: ; `(repr v n)` fails with `limit` rather than return more than `n` bytes; a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit`. See [`repr`](../language/string.md#repr); in a query element-wise: one string per row of a column, on every route */
    {"timeit", "(timeit <expr>)",
     "Evaluate an expression and return the elapsed time in milliseconds"},
    {".ipc.send", "(.ipc.send <handle: i32 or i64> <message: any serializable value> [<timeout-ms: int, > 0 or 0N>])",
     "Send a value over an IPC handle (sync request); optional third argument is a deadline in ms"},
    {".ipc.send.cb", "(.ipc.send.cb <handle: i32 or i64> <message: any serializable value> <fn: lambda of one argument> [<timeout-ms: int, > 0 or 0N>])",
     "Send a sync request without waiting: returns null at once, and fn gets the reply later from the poll loop (an error as the dict try gives), or an io error at the deadline or when the connection closes first"},
    {"do", "(do <expr>...)",
     "Sequential execution, returns last value"},
    /* docs: . Inside a query the earlier forms run once per query, over the selected rows, and the last form is planned as if alone, seeing their `let`s; under `by:` a `do` holding a `let` of a group's value (an aggregate of the rows) answers as the direct call over each group's rows ([`do` inside a query](../language/control-flow.md#do-inside-a-query)) */
    {"list", "(list <x: any>...)",
     "A list of its arguments, of any types"},
    {"enlist", "(enlist <x: any>...)",
     "Wrap value(s) in a vector (list of atoms)"},
    {"print", "(print <x: any>...) or (print <template: str, each % marks a value> <value: any>...)",
     "Print value without newline"},
    /* docs: ; a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit` */
    {"println", "(println <x: any>...) or (println <template: str, each % marks a value> <value: any>...)",
     "Print values with newline"},
    /* docs: ; a table prints as its dimensions, `<table 3x2>`: `show` prints its grid and `(format "%" t)` its contents (see [Printing a table](../data-types/collections.md#printing-a-table)); a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit` */
    {"show", "(show <x: any>...)",
     "Pretty-print a value (tables formatted)"},
    /* docs: ; a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output fails with `limit` */
    {"and", "(and <a: bool or num> <b: bool or num> ...)",
     "Logical AND; element-wise on vectors and lists, each element by its truthiness (zero, null and NaN are false), in a query too (lengths must match)"},
    /* docs: ; under `by:`, an operand that reads a group's aggregate and gives one value over every group's values is a `domain` error wherever it stands, when a group reaches it ([select](../queries/select.md), [#2136](https://github.com/RayforceDB/rayforce/issues/2136)) */
    {"or", "(or <a: bool or num> <b: bool or num> ...)",
     "Logical OR; element-wise on vectors and lists, each element by its truthiness, in a query too (lengths must match)"},
    /* docs: ; under `by:`, an operand that reads a group's aggregate and gives one value over every group's values is a `domain` error wherever it stands, when a group reaches it ([select](../queries/select.md), [#2136](https://github.com/RayforceDB/rayforce/issues/2136)) */
};

/* A builtin's registered name keeps at most 13 characters, so a longer name
 * reaches here cut off: an entry matches when its name is the one given, or
 * when the one given is the first 13 characters of a longer entry.  A cut-off
 * name that fits two entries (.sys.profile.enable, .sys.profile.reset) has no
 * match: it cannot be told which was called. */
#define FN_NAME_MAX 13

static bool name_matches(const char* entry, const char* name) {
    if (entry[0] != name[0]) return false;
    if (strcmp(entry, name) == 0) return true;
    return strlen(name) >= FN_NAME_MAX && strncmp(entry, name, FN_NAME_MAX) == 0;
}

/* The entry of `name`, in either table; NULL when there is none or the name is
 * ambiguous.  `*own` tells which table it came from. */
static bool own_message(const char* name, const char* msg);

static const ray_sig_entry_t* find_entry_scan(const char* name, bool* own, const char* msg) {
    const ray_sig_entry_t* hit = NULL;
    int found = 0;
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++)
        if (name_matches(sigs[i].name, name)) {
            if (strlen(name) < FN_NAME_MAX && strcmp(sigs[i].name, name) == 0) { *own = false; return &sigs[i]; }
            hit = &sigs[i]; *own = false; found++;
        }
    for (size_t i = 0; i < sizeof own_sigs / sizeof *own_sigs; i++)
        if (name_matches(own_sigs[i].name, name)) {
            if (strlen(name) < FN_NAME_MAX && strcmp(own_sigs[i].name, name) == 0) { *own = true; return &own_sigs[i]; }
            hit = &own_sigs[i]; *own = true; found++;
        }
    if (found == 1) return hit;
    /* A cut-off name that fits several entries (.sys.querylog and
     * .sys.querylog.enable, .sys.profile.enable and .sys.profile.reset): the
     * message begins with the full name of the builtin that wrote it. */
    if (found > 1 && msg && *msg) {
        const ray_sig_entry_t* pick = NULL;
        int picks = 0;
        for (size_t i = 0; i < sizeof own_sigs / sizeof *own_sigs; i++)
            if (name_matches(own_sigs[i].name, name) && own_message(own_sigs[i].name, msg)) {
                pick = &own_sigs[i]; picks++;
            }
        if (picks == 1) { *own = true; return pick; }
    }
    return NULL;
}

/* The scan above reads both tables and compares every name: about 470 strcmp per
 * noted error.  The tables are static, so each entry is put once in a hash table of
 * its key, the name cut at 13 characters (the longest a registered name keeps), and a
 * lookup visits only the entries of its own key.  The table is built on the first use,
 * by whichever thread gets there first; the others scan until it is ready.  An ambiguous
 * name (several entries on one key) goes to the scan, which tells them apart by the
 * message. */
#define SIG_KEY_LEN (FN_NAME_MAX + 1)
#define SIG_IDX_SIZE 2048u
#define SIG_NITEMS (sizeof sigs / sizeof *sigs + sizeof own_sigs / sizeof *own_sigs)
_Static_assert(SIG_NITEMS * 2 <= SIG_IDX_SIZE, "sig index too small for the tables");
typedef struct { char key[SIG_KEY_LEN]; const ray_sig_entry_t* e; bool own; } sig_item_t;
static sig_item_t sig_items[SIG_NITEMS];
static uint16_t sig_slots[SIG_IDX_SIZE];     /* item index + 1; 0 is empty */
static _Atomic int sig_idx_state;            /* 0 not built, 1 building, 2 ready */

static char search_fold(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c;
}

static const char* search_find(const char* field, const char* query, size_t len) {
    for (; *field; field++) {
        size_t i = 0;
        while (i < len && search_fold(field[i]) == query[i]) i++;
        if (i == len) return field;
    }
    return NULL;
}

int ray_sig_search(const char* text, size_t len, ray_search_hit_t out[RAY_SEARCH_LIMIT]) {
    if (!len || len > RAY_SEARCH_MAX_BYTES || memchr(text, 0, len)) return -1;
    char query[RAY_SEARCH_MAX_BYTES];
    bool blank = true;
    for (size_t i = 0; i < len; i++) {
        query[i] = search_fold(text[i]);
        if (!strchr(" \t\r\n\v\f", text[i])) blank = false;
    }
    if (blank) return -1;

    int total = 0;
    const size_t nsigs = sizeof sigs / sizeof *sigs;
    for (size_t i = 0; i < SIG_NITEMS; i++) {
        const ray_sig_entry_t* e = i < nsigs ? &sigs[i] : &own_sigs[i - nsigs];
        const char* match = search_find(e->name, query, len);
        int rank;
        if (match == e->name) rank = e->name[len] ? 1 : 0;
        else if (match) rank = 2;
        else if (search_find(e->summary, query, len)) rank = 3;
        else if (search_find(e->usage, query, len)) rank = 4;
        else continue;

        int64_t sym = ray_sym_find(e->name, strlen(e->name));
        if (!ray_env_global_builtin(sym)) continue;

        /* Keep only the best hits in order, even for a one-byte query. */
        int j = total < RAY_SEARCH_LIMIT ? total : RAY_SEARCH_LIMIT;
        total++;
        while (j > 0 && (out[j - 1].rank > rank ||
               (out[j - 1].rank == rank && strcmp(out[j - 1].name, e->name) > 0))) {
            if (j < RAY_SEARCH_LIMIT) out[j] = out[j - 1];
            j--;
        }
        if (j < RAY_SEARCH_LIMIT) out[j] = (ray_search_hit_t){e->name, e->summary, sym, rank};
    }
    return total;
}

ray_t* ray_repl_search_fn(ray_t* text) {
    if (text->type != -RAY_STR) return ray_error("type", ".repl.search expects a string");
    ray_search_hit_t hits[RAY_SEARCH_LIMIT];
    int n = ray_sig_search(ray_str_ptr(text), ray_str_len(text), hits);
    if (n < 0) return ray_error("domain", ".repl.search expects nonblank text of 1 to %d bytes without NUL",
                                RAY_SEARCH_MAX_BYTES);
    if (n > RAY_SEARCH_LIMIT) n = RAY_SEARCH_LIMIT;
    ray_t* out = ray_vec_new(RAY_SYM, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    int64_t* ids = ray_data(out);
    for (int i = 0; i < n; i++) ids[i] = hits[i].sym;
    return out;
}

static void sig_key(const char* name, char out[SIG_KEY_LEN]) {
    size_t n = strlen(name);
    if (n > FN_NAME_MAX) n = FN_NAME_MAX;
    memset(out, 0, SIG_KEY_LEN);
    memcpy(out, name, n);
}

static size_t sig_hash(const char key[SIG_KEY_LEN]) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < SIG_KEY_LEN && key[i]; i++) h = (h ^ (uint8_t)key[i]) * 16777619u;
    return (size_t)h & (SIG_IDX_SIZE - 1);
}

static void sig_index_build(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&sig_idx_state, &expected, 1)) return;
    size_t n = 0;
    for (int pass = 0; pass < 2; pass++) {
        const ray_sig_entry_t* t = pass ? own_sigs : sigs;
        size_t cnt = pass ? sizeof own_sigs / sizeof *own_sigs : sizeof sigs / sizeof *sigs;
        for (size_t i = 0; i < cnt; i++, n++) {
            sig_item_t* it = &sig_items[n];
            sig_key(t[i].name, it->key);
            it->e = &t[i];
            it->own = pass == 1;
            size_t h = sig_hash(it->key);
            while (sig_slots[h]) h = (h + 1) & (SIG_IDX_SIZE - 1);
            sig_slots[h] = (uint16_t)(n + 1);
        }
    }
    atomic_store_explicit(&sig_idx_state, 2, memory_order_release);
}

static const ray_sig_entry_t* find_entry(const char* name, bool* own, const char* msg) {
    int st = atomic_load_explicit(&sig_idx_state, memory_order_acquire);
    if (st != 2) {
        if (st == 0) sig_index_build();
        if (atomic_load_explicit(&sig_idx_state, memory_order_acquire) != 2)
            return find_entry_scan(name, own, msg);
    }
    /* The same builtin failing again and again (a try in a loop) is answered from
     * the last lookup of the thread, whose answer did not depend on the message. */
    static _Thread_local struct {
        char name[SIG_KEY_LEN + 2];
        const ray_sig_entry_t* e;
        bool own, valid;
    } last;
    size_t nlen = strlen(name);
    if (last.valid && nlen <= SIG_KEY_LEN && !memcmp(last.name, name, nlen + 1)) {
        *own = last.own;
        return last.e;
    }
    char key[SIG_KEY_LEN];
    sig_key(name, key);
    const sig_item_t* hit = NULL;
    int found = 0;
    const ray_sig_entry_t* res = NULL;
    bool res_own = false, decided = false;
    for (size_t h = sig_hash(key); sig_slots[h]; h = (h + 1) & (SIG_IDX_SIZE - 1)) {
        const sig_item_t* it = &sig_items[sig_slots[h] - 1];
        if (memcmp(it->key, key, SIG_KEY_LEN) || !name_matches(it->e->name, name)) continue;
        if (nlen < FN_NAME_MAX && strcmp(it->e->name, name) == 0) { res = it->e; res_own = it->own; decided = true; break; }
        hit = it; found++;
    }
    if (!decided) {
        if (found == 1) { res = hit->e; res_own = hit->own; decided = true; }
        else if (found > 1) return find_entry_scan(name, own, msg);   /* told apart by the message: not cached */
        else decided = true;                                           /* no entry: res stays NULL */
    }
    if (nlen <= SIG_KEY_LEN) {
        memcpy(last.name, name, nlen + 1);
        last.e = res; last.own = res_own; last.valid = true;
    }
    *own = res_own;
    return res;
}

/* The entry of a full builtin name, as .repl.signature and :h pass it:
 * matched whole first, because the error path's lookup keys a name of 13
 * bytes or more on its cut-off prefix and finds nothing where several share
 * it (.sys.querylog, .sys.querylog.enable, .sys.querylog.stats). */
static const ray_sig_entry_t* entry_by_full_name(const char* name) {
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++)
        if (strcmp(sigs[i].name, name) == 0) return &sigs[i];
    for (size_t i = 0; i < sizeof own_sigs / sizeof *own_sigs; i++)
        if (strcmp(own_sigs[i].name, name) == 0) return &own_sigs[i];
    bool own;
    return find_entry(name, &own, NULL);
}

const char* ray_sig_usage(const char* name) {
    const ray_sig_entry_t* e = entry_by_full_name(name);
    return e ? e->usage : NULL;
}

const char* ray_sig_summary(const char* name) {
    const ray_sig_entry_t* e = entry_by_full_name(name);
    return e ? e->summary : NULL;
}

/* Names other languages and tools give a builtin (#3084). */
static const struct { const char* name; const char* to[RAY_SIG_HINT_N]; } sig_synonyms[] = {
    {"cor",   {"pearson_corr", NULL}},
    {"mean",  {"avg", NULL}},
    {"shift", {"lag", NULL}},
    {"prev",  {"lag", NULL}},
    {"next",  {"lead", NULL}},
    {"keys",  {"key", NULL}},
    {"join",  {"left-join", "inner-join"}},
    {"index", {"at", "find"}},
};

/* The lengths a typo is looked for in.  One edit turns a third of all
 * two-letter names into some builtin, so those say nothing; the upper one is
 * past the longest builtin's name. */
#define HINT_LEN_MIN 3
#define HINT_LEN_MAX 32

/* Is `b` one typo from `a`: a byte added, dropped or replaced, or two
 * neighbours swapped? */
static bool one_typo(const char* a, size_t an, const char* b, size_t bn) {
    if (an > bn) {
        const char* t = a; a = b; b = t;
        size_t n = an; an = bn; bn = n;
    }
    if (bn - an > 1) return false;
    size_t i = 0;
    while (i < an && a[i] == b[i]) i++;
    if (an != bn) return memcmp(a + i, b + i + 1, an - i) == 0;
    if (i == an) return false;   /* the same name */
    if (memcmp(a + i + 1, b + i + 1, an - i - 1) == 0) return true;
    return i + 1 < an && a[i] == b[i + 1] && a[i + 1] == b[i] &&
           memcmp(a + i + 2, b + i + 2, an - i - 2) == 0;
}

int ray_sig_name_hints(const char* name, size_t len, const char* out[RAY_SIG_HINT_N]) {
    if (len < HINT_LEN_MIN || len > HINT_LEN_MAX) return 0;
    int n = 0;
    for (size_t i = 0; i < sizeof sig_synonyms / sizeof *sig_synonyms; i++) {
        if (strlen(sig_synonyms[i].name) != len || memcmp(sig_synonyms[i].name, name, len)) continue;
        for (int k = 0; k < RAY_SIG_HINT_N && sig_synonyms[i].to[k]; k++) {
            const char* to = sig_synonyms[i].to[k];
            if (ray_env_global_builtin(ray_sym_find(to, strlen(to)))) out[n++] = to;
        }
        return n;
    }
    const char* hit = NULL;
    for (size_t i = 0; i < SIG_NITEMS; i++) {
        size_t nsigs = sizeof sigs / sizeof *sigs;
        const char* e = i < nsigs ? sigs[i].name : own_sigs[i - nsigs].name;
        if (!one_typo(name, len, e, strlen(e))) continue;
        if (hit) return 0;
        hit = e;
    }
    if (!hit || !ray_env_global_builtin(ray_sym_find(hit, strlen(hit)))) return 0;
    out[0] = hit;
    return 1;
}

/* Does `msg` start with `cand` and then a colon, or "expects", "takes" or
 * "requires"?  ("select by: ..." is a query's own message, not a call shape.) */
static bool starts_with_word(const char* msg, const char* cand, size_t n) {
    if (n == 0 || strncmp(msg, cand, n) != 0) return false;
    if (msg[n] == ':') return true;
    if (msg[n] != ' ') return false;
    const char* w = msg + n + 1;
    return !strncmp(w, "expects", 7) || !strncmp(w, "takes", 5) || !strncmp(w, "requires", 8) ||
           !strncmp(w, "accepts", 7);
}

/* A message is the builtin's own when it begins with its name, written as the
 * builtin writes it: the name without a leading dot, without a trailing digit,
 * with its dashes dropped, or only its first or last dash-separated word
 * ("anti-join" says "antijoin:", "inner-join" says "join:", "scan-left" says
 * "scan:").  A call applied to a non-function says "call:". */
static bool own_message(const char* name, const char* msg) {
    if (!strncmp(msg, "call:", 5)) return true;
    if (*name == '.' && starts_with_word(msg, name, strlen(name))) return true;
    if (*name == '.') name++;
    if (!strcmp(name, "pmap")) name++;   /* pmap reports as map */
    size_t len = strlen(name);
    while (len > 1 && name[len - 1] >= '0' && name[len - 1] <= '9') len--;
    if (starts_with_word(msg, name, len)) return true;
    char joined[40] = {0};
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < sizeof joined; i++)
        if (name[i] != '-') joined[j++] = name[i];
    joined[j] = '\0';
    if (starts_with_word(msg, joined, j)) return true;
    const char* dash = memchr(name, '-', len);
    if (!dash) return false;
    if (starts_with_word(msg, name, (size_t)(dash - name))) return true;
    return starts_with_word(msg, dash + 1, len - (size_t)(dash + 1 - name));
}

ray_t* ray_sig_note_err(const char* name, ray_t* result) {
    /* The builtin that was called is the innermost one that noted the error: a call
     * nested inside another keeps the shape of the first, as it keeps the message.
     * Checked first, so an error passing up through nested builtins is looked up once. */
    if (ray_error_usage()) return result;
    if (!result || !RAY_IS_ERR(result) || result == RAY_OOM_OBJ) return result;
    /* type, length, rank and arity are about a call; domain only when about the
     * argument list (below).  The code is at most 7 bytes in the object: compare it by
     * length and bytes, no copy and no strcmp. */
    const char* c = (const char*)result->sdata;
    size_t cn = result->slen;
    bool domain = cn == 6 && !memcmp(c, "domain", 6);
    bool call = domain || (cn == 4 && (!memcmp(c, "type", 4) || !memcmp(c, "rank", 4))) ||
                (cn == 5 && !memcmp(c, "arity", 5)) || (cn == 6 && !memcmp(c, "length", 6));
    if (!call) return result;
    bool own;
    const char* old = ray_err_msg(result);
    /* A domain error is a bad value, not a bad call, unless it is about the
     * argument list: told from the message before any table is read. */
    if (domain && (!old || !strstr(old, " arg"))) return result;
    const ray_sig_entry_t* e = find_entry(name, &own, old);
    if (!e) return result;
    /* Only the own-message table needs the guard. */
    if (own && (!old || !*old || !own_message(e->name, old))) return result;
    if (old && strchr(old, '(')) {
        /* A message that already names the call shape is left alone (only a message
         * with a parenthesis can: most have none, and skip the formatting). */
        char head[40];
        snprintf(head, sizeof head, "(%s ", e->name);
        if (strstr(old, head)) return result;
    }
    /* The message stays what the builtin wrote: the call shape is a field of its
     * own, which the REPL prints and `try` hands to its handler. */
    ray_error_usage_set(e->usage);
    return result;
}

/* Append `src` to buf at *n, never past cap - 1. */
static void put_str(char* buf, size_t cap, size_t* n, const char* src) {
    size_t l = strlen(src);
    if (l > cap - 1 - *n) l = cap - 1 - *n;
    memcpy(buf + *n, src, l);
    *n += l;
}

ray_t* ray_sig_arity(const char* name, const char* want, int got) {
    bool own;
    const ray_sig_entry_t* e = find_entry(name, &own, NULL);
    const char* shown = e ? e->name : name;
    /* "<name>: takes <want> argument(s), got <n>", written by hand: this is the message of
     * a try in a loop, and four printf conversions were most of its cost. */
    char msg[160];
    size_t n = 0;
    put_str(msg, sizeof msg, &n, shown);
    put_str(msg, sizeof msg, &n, ": takes ");
    put_str(msg, sizeof msg, &n, want);
    put_str(msg, sizeof msg, &n, strcmp(want, "1") ? " arguments, got " : " argument, got ");
    char digits[12];
    size_t d = 0;
    unsigned v = got < 0 ? 0u : (unsigned)got;
    do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v && d < sizeof digits);
    char num[12];
    for (size_t i = 0; i < d; i++) num[i] = digits[d - 1 - i];
    num[d] = '\0';
    put_str(msg, sizeof msg, &n, num);
    msg[n] = '\0';
    ray_t* err = ray_error("arity", "%s", msg);
    if (e) ray_error_usage_set(e->usage);
    return err;
}
