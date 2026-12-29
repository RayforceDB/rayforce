# Vector Search

Embedding similarity, brute-force KNN, and HNSW-accelerated approximate nearest-neighbour search — composable with Rayfall's `select` for filter-aware retrieval.

## Data Model

An embedding column is a `RAY_LIST` whose entries are numeric vectors (preferably `RAY_F32`) of the same length `D`. Tables hold embeddings alongside any other column types — integers, strings, dates, symbols — and all columns project correctly through nearest-neighbour queries.

```lisp
(set docs (table [id title score emb]
    (list [0 1 2 3 4]
          (list "alpha" "beta" "gamma" "delta" "epsilon")
          [0.9 0.2 0.8 0.1 0.7]
          (list [1.0 0.0 0.0] [0.0 1.0 0.0]
                [0.0 0.0 1.0] [1.0 1.0 0.0]
                [1.0 0.0 1.0]))))
```

## Direct Distance & Similarity

The three binary metrics take two vectors and return a scalar, or a list of vectors and a query vector and return a score per row. `norm` takes one vector or list of vectors. It preserves representable lengths even when squaring the coordinates would overflow or underflow. `norm` returns null if a coordinate is missing or the length overflows when rounded to F64.

| Function | Returns | Range |
|---|---|---|
| `(.emb.cos-dist a b)` | cosine distance `1 − cos(a, b)` | `[0, 2]` — lower = closer |
| `(.emb.l2-dist a b)` | euclidean distance `||a − b||₂` | `[0, ∞)` — lower = closer |
| `(.emb.inner-prod a b)` | dot product `∑ aᵢ·bᵢ` | any real |
| `(norm x)` | L2 norm `||x||₂` | `[0, ∞)` |

```lisp
(.emb.cos-dist [1.0 0.0] [0.0 1.0])         ; → 1.0 (orthogonal)
(.emb.l2-dist  [0.0 0.0] [3.0 4.0])         ; → 5.0
(.emb.inner-prod [1.0 2.0] [3.0 4.0])      ; → 11.0
(norm    [3.0 4.0])                 ; → 5.0
```

## Brute-force K-Nearest-Neighbours

`(.emb.knn col query k [metric])` scans a full LIST column and returns the top-K rows as a table with `_rowid` and `_dist` columns (ascending by distance). The metric defaults to `'cosine`; also supports `'l2` and `'ip` (inner-product, sorted by `−dot` so lower = closer matches the other metrics).

```lisp
(.emb.knn (at docs 'emb) [1.0 0.0 0.0] 3 'cosine)
; ┌────────┬───────┐
; │ _rowid │ _dist │
; │  I64   │  F64  │
; ├────────┼───────┤
; │ 0      │ 0.0   │
; │ 4      │ 0.29  │
; │ 3      │ 0.29  │
; └────────┴───────┘
```

Exact `nearest: (.emb.knn …)` uses the same query precision as standalone `.emb.knn`, including after a filter. F64 and integer rows use double-precision query values. F32 rows use the float kernel. Casting the query to F32 rounds its values before the search and can change which row is closest.

## HNSW Indexes

Build a hierarchical navigable small-world graph over an embedding column for sub-linear nearest-neighbour queries. All three metrics are indexed natively and the chosen metric persists through save/load.

### Building

```lisp
; (.emb.hnsw.build col [metric] [M] [ef_construction])
(set idx (.emb.hnsw.build (at docs 'emb) 'cosine 16 100))
```

Defaults: `metric='cosine`, `M=16`, `ef_construction=200`. The returned handle is an atom tagged `RAY_ATTR_HNSW`; the underlying `ray_hnsw_t*` is rc-managed — rebinding, scope exit, and process teardown all release the index automatically.

### Querying

```lisp
; (.emb.ann handle query k [ef_search])
(.emb.ann idx [1.0 0.0 0.0] 3)
; ┌────────┬───────┐
; │ _rowid │ _dist │
; ├────────┼───────┤
; │ 0      │ 0.0   │
; │ 3      │ 0.29  │
; │ 4      │ 0.29  │
; └────────┴───────┘
```

### Persistence & Lifecycle

Rayforce builds the base layer in row ID order so it can locate each row's neighbours directly. During construction, a temporary map locates rows in the upper layers. Queries use binary search in those layers. Saved indexes with a different slot order remain readable and may require a linear scan when looking up a row.

```lisp
(.emb.hnsw.set "/tmp/rayforce-docs-hnsw" idx)
(set idx2 (.emb.hnsw.get "/tmp/rayforce-docs-hnsw"))
(.emb.hnsw.info idx2)     ; dict: {nrows dim metric nlayers M efc}
(.emb.hnsw.free idx2)     ; optional — rc-managed, will free on scope exit too
```

## Filter-Aware ANN via `select … nearest`

The `select` form accepts a `nearest:` clause that composes WHERE filtering with HNSW-backed (or brute-force) top-K retrieval in one query. The filter predicate is pushed into HNSW's beam search as an iterative scan — rejected candidates are still traversed for graph connectivity but don't consume result slots.

```lisp
(select {from: docs
         where: (> score 0.5)
         nearest: (.emb.ann idx [1.0 0.0 0.0])
         take: 10})
; Returns top-10 rows of `docs` whose score > 0.5, ordered by cosine
; distance to the query.  The implicit projection returns source
; columns only; to include _dist, name it in the output projection.
```

Brute-force variant on a column reference (no pre-built index needed):

```lisp
(select {from: docs
         nearest: (.emb.knn emb [1.0 0.0 0.0])
         take: 3})
```

In `nearest: (.emb.knn column query [metric])`, the metric defaults to cosine. Supply `cosine`, `l2`, or `ip` as a bare or quoted symbol (for example, `l2` or `'l2`). Unknown symbols and non-symbols raise a `domain` error. Metric expressions are never evaluated. If you relied on a non-symbol silently selecting cosine, omit the metric or pass `'cosine`.

The source may be a partitioned table (`.db.parted.get`): a column that is a list of vectors in every partition is searched as one column, on disk and in a day inserted in memory alike, and a `where:` on the partition key or on any other column narrows the rows first. The answer is a flat table, the partition key among its columns.

```lisp
(set docs (.db.parted.get "/data/memory/" 'vectors))
(select {from: docs
         where: (== kind 'memory)
         nearest: (.emb.knn vec (.emb.encode m "how the store is rebuilt"))
         take: 20})
```

### Projection & `_dist`

The rerank step emits a synthetic `_dist` column, but it is **not** included in the default output — `(select {from: t nearest: …})` returns the source schema exactly, preserving shape compatibility with `(select {from: t})`. To include the distance, reference `_dist` in an explicit projection:

```lisp
(select {id: id title: title d: _dist
         from: docs
         where: (> score 0.5)
         nearest: (.emb.ann idx [1.0 0.0 0.0])
         take: 5})
```

### Metric Symbols

Accepted by `.emb.hnsw.build`, `.emb.knn`, and the `nearest` clause:

- `'cosine` — `1 − cos(a, b)`, lower = closer (default)
- `'l2` — euclidean distance, lower = closer
- `'ip` — negated inner product, lower = closer

## Reference

| Function | Arity | Signature | Description |
|---|---|---|---|
| `.emb.cos-dist` | 2 | `(.emb.cos-dist a b)` | Cosine distance between two vectors; a vector and a vector give an atom, a list of vectors and a vector give a vector |
| `.emb.l2-dist` | 2 | `(.emb.l2-dist a b)` | Euclidean distance between two vectors |
| `.emb.inner-prod` | 2 | `(.emb.inner-prod a b)` | Inner product of two vectors |
| `norm` | 1 | `(norm x)` | Euclidean (L2) norm of a numeric vector, or of each vector in a list |
| `.emb.knn` | 3–4 | `(.emb.knn col query k [metric])` | Exact k nearest neighbours by brute force |
| `.emb.hnsw.build` | 1–4 | `(.emb.hnsw.build col [metric] [M] [ef_c])` | Build an HNSW index over an embedding column |
| `.emb.ann` | 3–4 | `(.emb.ann handle query k [ef_s])` | Approximate k nearest neighbours through an HNSW index |
| `.emb.hnsw.set` | 2 | `(.emb.hnsw.set path handle)` | Persist an index to a directory |
| `.emb.hnsw.get` | 1 | `(.emb.hnsw.get path)` | Load an index from a directory |
| `.emb.hnsw.free` | 1 | `(.emb.hnsw.free handle)` | Release an index early (indexes are reference-counted, so this is optional) |
| `.emb.hnsw.info` | 1 | `(.emb.hnsw.info handle)` | Dict describing an index: `nrows`, `dim`, `metric`, `nlayers`, `M`, `efc` |

## Design Notes

- **Distance convention.** All metrics encode as "lower = closer" for consistent sort ordering. Direct math builtins (`cos-sim`-style semantics) aren't provided separately — compute `(- 1.0 (.emb.cos-dist a b))` if needed.
- **Handle lifecycle.** HNSW handles are rc-managed through Rayforce's ownership semantics: a deep clone is produced on `ray_cow`, ownership transfers via detach on realloc, and the underlying index is freed when the last reference drops. `(.emb.hnsw.free h)` is idempotent and not required for correctness.
- **Iterative scan bounds.** Filter-aware ANN pushes the predicate into the beam but remains locality-bounded by HNSW's graph reachability from the query's entry point. For pathologically selective filters on clustered data, results may be fewer than K; multi-entry restart is future work.
- **Allocation-failure contract.** All HNSW search entry points return a distinct sentinel (`-1`) on allocation failure — every caller surfaces this as `ray_error("oom", …)` rather than a silently-empty result.
