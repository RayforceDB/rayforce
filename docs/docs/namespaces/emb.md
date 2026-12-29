# `.emb.*` — embeddings and vector search

Distances between numeric vectors, exact nearest neighbours, the HNSW index for approximate ones, and the model that turns text into vectors in the first place. An embedding column is a list whose entries are numeric vectors of one length; see [Vector Search & HNSW](../graph/vector-search.md) for the worked reference, persistence and the `nearest:` clause of `select`.

These functions were global names (`cos-dist`, `knn`, `hnsw-build`, …) before they were gathered here. The old names are gone. The index has a sub-namespace of its own, `.emb.hnsw.*`, and is read from and written to disk with `get` and `set`, the path first, as tables are with `.db.splayed.get` and `.db.splayed.set`. `norm` is linear algebra and stays a global name, beside `mmu`, `inv` and the rest.

## Reference

| Function | Arity | Flags | Description |
|---|---|---|---|
| [`.emb.cos-dist`](#emb-cos-dist) | binary | — | Cosine distance between two vectors |
| [`.emb.inner-prod`](#emb-inner-prod) | binary | — | Inner product of two vectors |
| [`.emb.l2-dist`](#emb-l2-dist) | binary | — | Euclidean distance between two vectors |
| [`.emb.knn`](#emb-knn) | variadic | — | Exact k nearest neighbours by brute force |
| [`.emb.hnsw.build`](#emb-hnsw-build) | variadic | — | Build an HNSW index over an embedding column |
| [`.emb.ann`](#emb-ann) | variadic | — | Approximate k nearest neighbours through an HNSW index |
| [`.emb.hnsw.info`](#emb-hnsw-info) | unary | — | Dict describing an index |
| [`.emb.hnsw.set`](#emb-hnsw-set) | binary | restricted | Persist an index to a directory |
| [`.emb.hnsw.get`](#emb-hnsw-get) | unary | restricted | Load an index from a directory |
| [`.emb.hnsw.free`](#emb-hnsw-free) | unary | restricted | Release an index early |
| [`.emb.model.get`](#emb-model-get) | unary | restricted | Open a text-embedding model from a directory |
| [`.emb.model.info`](#emb-model-info) | unary | — | Dict describing a model |
| [`.emb.tokens`](#emb-tokens) | binary | — | The token ids a model cuts a text into |
| [`.emb.encode`](#emb-encode) | variadic | — | The vector of a text, or of each of many |

For two standalone vectors, `.emb.cos-dist`, `.emb.inner-prod` and
`.emb.l2-dist` use the F32 kernel only when both inputs are F32. Mixed
pairs use double precision in either order. For a column of vectors,
the row type still determines the precision, as in [`.emb.knn`](#emb-knn).

## `.emb.cos-dist` { #emb-cos-dist }

Signature: `(.emb.cos-dist a b)`. Cosine distance, `1 - cos(a, b)`: lower is closer. Both operands are numeric vectors of the same length.

```lisp
(.emb.cos-dist [1.0 0.0] [0.0 1.0])   ;; => 1.0
(.emb.cos-dist [0.0 0.0] [1.0 0.0])   ;; => 1.0, a zero vector is orthogonal to everything
(.emb.cos-dist [0Nf 1.0] [1.0 0.0])   ;; => 0Nf
```

Coordinates whose squares overflow or underflow (in F64, magnitudes beyond about `1e154`, or so small that the sum of squares is below about `1e-292`) are scaled by powers of two first, so `(.emb.cos-dist [3e200 4e200] [3e200 4e200])` is `0.0`. A vector of zeros, or one with a missing coordinate, gives the answer it gives at ordinary magnitudes.

A null coordinate in either vector makes the distance missing, `0Nf`, even when the other vector is all zeros; this holds in either argument order, for F32 and F64, and for each row of a column. Up to 3.6 such a pair gave `1.0`, as if the vectors were orthogonal; to get that value back, fill the missing distances, `(fill 1.0 (.emb.cos-dist col q))`. An integer null, `0Ni` or `0Nl`, is a null coordinate too, in every metric here, in `.emb.knn`, in the query of `nearest: (.emb.knn …)` and in `norm`; up to 3.6 it counted as its sentinel, about -2.1e9 for `0Ni` and -9.2e18 for `0Nl`, so `(.emb.l2-dist [0Ni 1i] [1.0 0.0])` was `2.14748e+09`, `(.emb.l2-dist [0Nl 1] [1.0 0.0])` was `9.22337e+18` and `(.emb.cos-dist [0Ni 1i] [1.0 0.0])` was `2.0`.

## `.emb.inner-prod` { #emb-inner-prod }

Signature: `(.emb.inner-prod a b)`. The inner product: higher is closer.

## `.emb.l2-dist` { #emb-l2-dist }

Signature: `(.emb.l2-dist a b)`. Euclidean distance: lower is closer.

Differences whose squares overflow or underflow (in F64, magnitudes beyond about `1e154`, or so small that the sum of squares is below about `1e-292`) are scaled by powers of two first, so `(.emb.l2-dist [3e200 4e200] [0.0 0.0])` is `5e200`. The distance is null when a coordinate is missing or when the distance itself is past the largest F64. In a column of F32 rows each row is compared in F32, so to it a query coordinate past the F32 range (about `3.4e38`) is infinite and its distance null: `(.emb.l2-dist (list (as 'F32 [1.0 1.0])) [1e300 0.0])` is `[0Nf]`, though the pair alone, `(.emb.l2-dist (as 'F32 [1.0 1.0]) [1e300 0.0])`, is computed in F64 and is `1e300`.

## `.emb.knn` { #emb-knn }

Signature: `(.emb.knn col query k [metric])`. Scans every vector of `col` and returns a table `{_rowid, _dist}` of the `k` nearest to `query`, ascending by distance. `metric` is `'cosine` (default), `'l2` or `'ip`. No index is needed; it is the right tool for small columns and one-off queries.

The scan is exact and runs on the worker pool: a column of F32 or F64 vectors is computed in its own width, a run of rows to a worker, each keeping its own best. A row whose sums of squares overflow or underflow that width (in F64 beyond about `1e154` or with a sum of squares below about `1e-292`; in F32 beyond about `1e19` or with a sum of squares below about `1e-31`) is worked out again in F64, scaled by powers of two, against the query in that same width: an F32 row still sees the query rounded to F32, so a query coordinate past the F32 range is infinite to it: its `l2` is null, and so is its `cosine`, except that a row whose squares all round to zero in F32 (a row of zeros, or of coordinates below about `3e-23`) is at `1.0`. Of rows as near as each other the earlier comes first, so the answer does not depend on the number of workers. The same scan serves `nearest: (.emb.knn …)` in `select`, with or without a `where:`, over a table in memory or a partitioned one, and a distance over a whole column (`(.emb.cos-dist col query)`) is shared out the same way.

A row whose distance is missing (a null coordinate in the row or in the query, or a distance out of the F64 range) still counts: it ranks after every row that has a distance, missing rows among themselves by row, and its `_dist` is `0Nf`. So `k` rows come back whenever the column has `k`, and with a null query they are the first `k` rows, each at `0Nf`. Up to 3.6 a missing distance could take any place in the answer, also ahead of an exact match, depending on the order of the rows and the number of workers, and `_dist` showed it as `nan` or `-nan`. To leave such rows out, filter them in `where:` or drop the `0Nf` rows of the answer.

```lisp
(.emb.knn vecs [0.1 0.2 0.3 0.4] 2)
(at (.emb.knn (list [0Nf 1.0] [1.0 0.0] [2.0 0.0]) [1.0 0.0] 3 'l2) '_rowid)   ;; => [1 2 0]
```

Earlier versions gave rows of extreme magnitude (as above, squares overflowing or underflowing their width) `0Nf`, `0` or `1` and ranked them by that. To keep such vectors out of a search, filter them first, by bounds your application chooses: no bound gives back the old answers exactly. Keep rows of zeros apart, as a lower bound would drop them too:

```lisp
(set m (map (fn [r] (max (abs r))) rows))
(set keep (where (or (== m 0.0) (and (>= m 1e-100) (<= m 1e100)))))
(.emb.knn (at rows keep) query 10)   ;; _rowid indexes `keep`
```

## `.emb.hnsw.build` { #emb-hnsw-build }

Signature: `(.emb.hnsw.build col [metric] [M] [ef_construction])`. Returns an index handle. Defaults: `'cosine`, `M=16`, `ef_construction=200`.

## `.emb.ann` { #emb-ann }

Signature: `(.emb.ann handle query k [ef_search])`. Returns `{_rowid, _dist}` for the approximately `k` nearest, ascending by distance. A positive `k` above the index size is treated as the number of indexed rows.

For all three metrics, a null coordinate makes the distance `0Nf`, including for cosine against a zero vector. Among candidates reached by the graph, missing distances rank after all numeric distances, including infinity. Search is approximate and can return fewer than `k` rows, even when every indexed row has a null coordinate.

If the **query** contains a null, every distance is `0Nf`. Search skips the graph and returns the first `k` rows in row ID order, or all eligible rows if fewer qualify. Under `nearest: (.emb.ann …)`, only rows passing `where:` count.

Integer nulls (`0Ni`, `0Nl`) also count as missing in queries and newly built indexes. Older indexes stored them as numbers. Rebuild from the original column to recover those nulls.

```lisp
(set h (.emb.hnsw.build vecs 'cosine 16 200))
(.emb.ann h [0.1 0.2 0.3 0.4] 2 50)
```

## `.emb.hnsw.info` { #emb-hnsw-info }

Signature: `(.emb.hnsw.info handle)`. A dict: `{nrows dim metric nlayers M efc}`.

## `.emb.hnsw.set` { #emb-hnsw-set }

Signature: `(.emb.hnsw.set path handle)`. Writes the index to a directory; the metric is kept.

## `.emb.hnsw.get` { #emb-hnsw-get }

Signature: `(.emb.hnsw.get path)`. Returns a handle to the index saved at `path`.

## `.emb.hnsw.free` { #emb-hnsw-free }

Signature: `(.emb.hnsw.free handle)`. Releases the index now. Optional: a handle is reference-counted and is released when the last binding to it goes.

## Text into vectors

A text-embedding model runs inside the engine: no service to call and no library to link. The model is a directory as its publisher ships it, holding `config.json`, `tokenizer.json` and `model.safetensors`; the engine reads the three with its own readers and computes on its worker pool with the kernel `mmu` has. The weights are mapped, not loaded: every tensor is used where the file has it, nothing of them is copied, and a page is read from disk when a text first needs it, so opening a model costs the tokenizer alone and two processes that open one model share its memory.

```lisp
(set m (.emb.model.get "models/my-encoder"))
(set docs ["how to restart the service" "the quarterly numbers" "restarting after a crash"])
(set t (table [text vec] (list docs (.emb.encode m docs))))
(select {from: t nearest: (.emb.knn vec (.emb.encode m "restart")) take: 2})
```

What is read: encoders of the BERT family (`"model_type": "bert"` in `config.json`: absolute positions, GELU, layer norm after each sublayer) with a Unigram tokenizer and F32 weights. The vector of a text is the last layer averaged over its tokens and scaled to length one, so cosine distance and inner product order results alike. A model of another family is refused by name rather than computed wrongly.

Models differ in what they expect around a text; many are trained with a prefix such as `"query: "` or `"passage: "`, and that is the caller's to add. The text is tokenized exactly as given: leading and trailing whitespace is part of it, so `trim` a text first where the wrapper you compare against does.

## `.emb.model.get` { #emb-model-get }

Signature: `(.emb.model.get dir)`. Opens the model in `dir` and returns a handle. Opened the way other disk data is: with `get`, the path first. The handle is reference-counted and the model never changes, so binding it to another name shares the one model; it is released when the last binding goes, and there is no function to free it.

## `.emb.model.info` { #emb-model-info }

Signature: `(.emb.model.info handle)`. A dict: `{kind tokenizer vocab dim layers heads inner tokens}`: the family, how text is cut, the size of the vocabulary, the length of a vector, the encoder's shape, and the most tokens a text may have.

## `.emb.tokens` { #emb-tokens }

Signature: `(.emb.tokens handle text)`. The ids the model's tokenizer cuts `text` into, an I32 vector with the begin and end marks; a vector of strings gives a list of them. Use it to count what a text costs, or to see where a long one will be cut.

```lisp
(count (.emb.tokens m "how to restart the service"))
```

## `.emb.encode` { #emb-encode }

Signature: `(.emb.encode handle text [max-tokens])`. The vector of `text`: F32, of the model's `dim`, of length one. A vector of strings gives a list of vectors, one for each; that list is an embedding column as `.emb.knn` and `.emb.hnsw.build` take it.

Either way the worker pool is used. Many texts go to the workers whole, a text to each. One text, or fewer texts than there are workers, is computed by all the workers together: the rows of each matrix product and the heads of attention are shared out, so a single long text does not wait on one core.

A text of more tokens than the model allows (`tokens` in `.emb.model.info`), or than `max-tokens` when that is given and smaller, is cut to its beginning. The cost of a text grows faster than its length, so a smaller `max-tokens` is the way to trade the tail of long texts for speed.
