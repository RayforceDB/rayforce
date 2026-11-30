# Pipeline & Optimizer

## Three-Phase Pipeline

Every Rayforce query goes through three phases:

1. **Build** — Construct a lazy DAG of operations using the C API or Rayfall `select`/`update` builtins. No data is processed at this stage.
2. **Optimize** — Transform the DAG through multiple optimization passes that rewrite, reorder, and fuse operations.
3. **Execute** — Walk the optimized DAG and process data in 1024-element morsels. Element-wise subtrees are compiled to flat bytecode at execution time and evaluated over per-worker scratch buffers without intermediate materialization.

```c
/* Phase 1: Build the DAG (lazy, no data movement) */
ray_graph_t* g    = ray_graph_new(table);
ray_op_t*    x    = ray_scan(g, "x");
ray_op_t*    y    = ray_scan(g, "y");
ray_op_t*    sum  = ray_add(g, x, y);
ray_op_t*    pred = ray_gt(g, sum, ray_const_i64(g, 100));
ray_op_t*    filt = ray_filter(g, sum, pred);

/* Phase 2 + 3: Optimize and execute (called internally) */
ray_t* result = ray_execute(g, filt);

ray_graph_free(g);
```

## DAG Node Structure

### ray_op_t — Base Node (32 bytes)

Every operation in the DAG is represented by a 32-byte `ray_op_t` that fits in a single cache line:

```c
typedef struct ray_op {
    uint16_t       opcode;     /* OP_ADD, OP_SCAN, OP_FILTER, etc.  */
    uint8_t        arity;      /* 0, 1, or 2                        */
    uint8_t        flags;      /* OP_FLAG_DEAD                      */
    int8_t         out_type;   /* inferred output type               */
    uint8_t        pad[3];
    uint32_t       id;         /* unique node ID                    */
    uint32_t       est_rows;   /* estimated row count                */
    struct ray_op*  inputs[2];  /* NULL if unused                    */
} ray_op_t;
```

Key design decisions:

- **32-byte alignment** — nodes are allocated from a contiguous array in the `ray_graph_t`, keeping the DAG hot in L1 cache during optimization walks.
- **At most 2 inputs** — binary operations use both; unary ops use `inputs[0]` only; sources have both NULL.
- **Flags** — `OP_FLAG_DEAD` marks nodes removed by DCE.
- **est_rows** — an advisory row-count estimate populated by type inference. It is not the selectivity key used by the current filter-reorder pass.

### ray_op_ext_t — Extended Node

Operations that need more state (GROUP, SORT, JOIN, WINDOW, PIVOT, and all graph ops) use an extended node that embeds `ray_op_t` as its first field, followed by a union of operation-specific data:

- **GROUP**: key columns, aggregation ops and inputs, key/agg counts
- **SORT**: column array, descending flags, nulls-first flags
- **JOIN**: left/right key columns, join type (inner/left/full)
- **WINDOW**: partition keys, order keys, function kinds, frame specification
- **PIVOT**: index columns, pivot column, value column, aggregation op
- **Graph ops**: relationship pointer, SIP selection bitmap, direction, depth limits, damping factor, weight column, coordinate columns
- **WCO**: relationship array, variable count
- **Vector similarity**: query vector, dimension, k, ef_search (HNSW)

### ray_graph_t — Operation Graph

```c
typedef struct ray_graph {
    ray_op_t*       nodes;       /* contiguous array of op nodes       */
    uint32_t       node_count;  /* number of nodes                   */
    uint32_t       node_cap;    /* allocated capacity                */
    ray_t*          table;       /* bound table (column source)       */
    ray_t**         tables;      /* multi-table registry               */
    uint16_t       n_tables;    /* number of registered tables        */
    ray_op_ext_t**  ext_nodes;   /* tracked extended nodes for cleanup */
    uint32_t       ext_count;
    uint32_t       ext_cap;
    ray_t*          selection;   /* RAY_SEL bitmap (lazy filter)       */
} ray_graph_t;
```

## Optimizer Passes

The optimizer runs multiple passes in a fixed order. Each pass walks the DAG and rewrites it in-place.

### 1. Type Inference

Bottom-up pass that propagates types from leaf nodes (SCAN, CONST) through the DAG. Determines the `out_type` of every node and populates `est_rows` estimates. This information drives all subsequent passes.

### 2. Constant Folding

Evaluates operations on constant inputs at optimization time. For example, `ray_add(const(2), const(3))` is replaced with `const(5)`. Applies to all element-wise arithmetic, comparisons, and logical operations.

### 3. Idiom Rewrite

Recognizes high-level expression patterns and rewrites them to more efficient equivalents before later passes run. For example, `count(distinct col)` is rewritten to use a dedicated HLL-backed distinct-count aggregate node. When a predicate is compiled, an `or` of `==` on one integer, temporal or symbol column against literals of its type becomes that column's `in`, one pass over the column instead of a fused `or` that gives up past a few terms. Because this pass may replace the root, it runs before predicate pushdown and SIP.

### 4. Sideways Information Passing (SIP)

Propagates selection bitmaps backward through `OP_EXPAND` chains. When a filter follows a graph expansion, SIP creates a `RAY_SEL` bitmap on the source side that allows the executor to skip source nodes whose neighbors would all fail the downstream filter. See [SIP Optimization](../graph/algorithms.md#sip) for details.

### 5. Factorize

Marks multi-hop graph expansions for factorized execution. Sets the `factorized` flag on EXPAND/VAR_EXPAND nodes, enabling output as `ray_fvec_t` / `ray_ftable_t` instead of flat vectors. Avoids cross-product materialization in multi-join graph patterns.

### 6. Predicate Pushdown

Pushes `OP_FILTER` nodes closer to data sources by walking the DAG up to four times until no further rewrites are possible. The pass has three arms:

**SELECT/ALIAS arm.** A filter above a `SELECT` or `ALIAS` node is swapped below it — `FILTER(pred, SELECT(x))` becomes `SELECT(FILTER(pred, x))` — provided the `SELECT`/`ALIAS` node has only a single consumer (a multi-consumer rewrite would corrupt shared branches).

**GROUP arm.** A HAVING-style filter above a `GROUP` node is pushed below the group when every scan referenced by the predicate maps to a plain `OP_SCAN` group-key column (same symbol name, not an aggregate output). Because every row in a group shares its key value, a row passes the HAVING predicate if and only if the original source row passes the equivalent filter, making the rewrite semantics-preserving. Predicates that reference aggregate outputs (`v_sum`, `v_count`, etc.) match no key and remain above the group as true HAVING filters. The GROUP arm also refuses to push into factorized-expand pipelines (detected by a `_src` key scan). At execution time the executor runs the interposed pushed filter through the same selection bitmap it already honors for every `OP_GROUP` dispatch. At most one filter is pushed per group; a second chained HAVING predicate stays above.

**EXPAND arm.** A filter above an `OP_EXPAND` node is pushed to the expand's source input when all scans in the predicate are reachable from that source subtree, reducing source rows before the graph traversal. The single-consumer guard applies here too.

### 7. Filter Reorder

Splits and reorders only predicates whose complete resolved expression trees are proved invariant under an order-preserving restriction of the same default-source rows. Both the query front end's AND constructor and the optimizer apply this check before turning a conjunction into sequential filters. An aggregate or running expression cannot acquire an earlier conjunct's survivors as its input merely because that conjunct was cheaper. This is distinct from a final SELECT aggregate, which legitimately consumes the rows selected by WHERE.

The proof checks scalar/row shapes, source identity and hidden operands, not merely whether a predicate contains a scan or produces a scalar. General captured row vectors are refused; fixed typed membership sets have a separate operand role. Unsupported shapes and the bounded analysis limits (4096 graph nodes, depth64) decline the optimization, not the language expression. An unproved predicate is a reorder barrier. Established input/default-table correspondence and the existing GROUP, pushed-filter and shared-consumer restrictions are still required; this expression proof alone does not justify arbitrary structural-input or no-compaction rewrites. It proves value invariance, not general exception or OOM ordering equivalence.

Within an eligible run, static selectivity classes derived from opcode, operand type and constant presence dominate a coarse per-row cost score. Wide constant equality/membership is ranked ahead of neutral shapes; neutral predicates are ordered by cost. SYM equality remains neutral because the logical type alone does not reveal dictionary cardinality. These are static heuristics, not measured selectivities or an `est_rows`-based cost model.

### 8. Projection Pushdown

Identifies which columns are actually needed by the query and pushes projection below joins and group-by operations. Columns that are never referenced after a certain point are dropped early, reducing memory bandwidth and intermediate result sizes. A grouped select whose `where:` runs as its own filter gathers only the columns its keys and outputs name. It gathers every column when an output may read others by name: a lambda, `eval`, or a call whose function is computed at run time, such as `((at (value (env 0)) k) 1)`, or a higher-order builtin given anything but a builtin by name.

The same holds across a nested select. A select whose only clauses are `where:` and, optionally, `take:` keeps rows and adds no columns, so when it is the `from:` of a select that names the columns it reads, it gathers just those columns of the rows it keeps: `(select {from: (select {from: t where: (== a 'x)}) by: b n: (count id)})` gathers `b` and `id`, not every column of `t` (of every partition, on a partitioned table). The `where:` and `take:` still read their own columns. A symbol literal in the outer select, `'x`, `(quote x)` or a symbol vector such as `['x 'y]`, counts as naming the column of each name it holds, so `(sum (== s 'x))` keeps `s` and the column `x` if there is one. A dotted symbol literal such as `'x.y` (a ticker like `'XAMPLE.B`) is data in the same way: it keeps `x.y` and `x`, unless its first segment holds a lambda or a container (a dictionary, or a namespace root such as `.sys`), which keeps every column. A bare dotted name, `x.y` unquoted, reads a path and is judged as a name. Such an outer select keeps the narrowing only while every call in it is to a builtin that reads nothing but its arguments: a lambda, a function fetched at run time (`(map (get (env 0) 'f) …)`), `eval`, `resolve`, `env`, `let`, `try` or a higher-order builtin given anything but a builtin by name keeps every column, since the function called may read any column by name. An outer select that names no columns (`(select {from: (select {from: t where: …})})`) or one that reads columns by other means keeps them all. The outer select's names are judged before the inner select runs, so the narrowing also needs the inner select's clauses to be free of effects: a `where:` that calls a helper doing `(set neg f)` could make a builtin the outer select calls into a lambda reading another column, and such an inner select keeps every column.

### 9. Partition Pruning

For partitioned tables, derives a necessary mask from supported literal predicates on the partition key and checks whether the remaining query shape is local to the retained partitions. Unsupported or nonlocal shapes keep the original source. The residual filter still runs; this is not a universal physical-I/O guarantee. See [Partition Pruning](../storage/index.md#partition-pruning) for supported forms and proof limits, and [block offloading](offloading.md) for later segment work.

### 10. Dead Code Elimination (DCE)

Removes nodes marked `OP_FLAG_DEAD` that have no live consumers. Cleans up the DAG after all other passes.

## Morsel-Driven Execution

### Morsel Processing

All vector processing in Rayforce is chunked into **morsels** of 1024 elements (`RAY_MORSEL_ELEMS`). This constant is tuned to fit in L1 cache across all supported architectures.

```c
typedef struct {
    ray_t*    vec;          /* source vector                     */
    int64_t  offset;       /* current position (element index)  */
    int64_t  len;          /* total length of vector            */
    uint32_t elem_size;    /* bytes per element                 */
    int64_t  morsel_len;   /* elements in current morsel        */
    void*    morsel_ptr;   /* pointer to current morsel data    */
    uint8_t* null_bits;    /* current morsel null bitmap        */
    uint8_t  null_bits_buf[RAY_MORSEL_ELEMS / 8];
    uint8_t  bits_buf[RAY_MORSEL_ELEMS * 8]; /* a Bits morsel's bytes, a Range / Const / Packed morsel's rows */
} ray_morsel_t;
```

The morsel iterator API:

```c
ray_morsel_init(&m, vec);             /* initialize iterator       */
while (ray_morsel_next(&m)) {         /* advance to next morsel    */
    /* process m.morsel_ptr[0..m.morsel_len) */
}
```

**Decode on entry.** A vector in a packed encoding is never decoded whole for a scan. For a Bits boolean vector (one bit per row, see [Physical Encodings](../data-types/index.md#physical-encodings)) `ray_morsel_next` unpacks only the current morsel's rows from the bit words into the iterator's own `bits_buf` and points `morsel_ptr` at it, so the loop body sees the one-byte-per-row morsel it always did. The column scans of the executor bind a Bits column as a source that is read by range (`ray_col_range`, `store/colrange.h`, the same path as a compressed column): each range read unpacks the requested rows into the scan's fixed scratch, so compiled expressions, reductions, aggregates and group keys read a Bits column morsel by morsel. Operations whose answer follows from the segment summaries (`sum`, `where`, filters, `not`, `and`, `or`) read the words directly instead.

A Range or Const vector (rows computed from the header) is read the same way: `ray_morsel_next` generates the morsel's rows into `bits_buf` (elements up to 8 bytes; a Const of guids takes the pinned decode), and a column scan generates the requested rows into its fixed scratch, so a scan over `(til n)` or a broadcast constant column never materialises the column. Reductions, comparisons with an atom and arithmetic with a constant answer from the header before any scan is built.

A Packed vector (narrow lanes over a base) is read the same way again: `ray_morsel_next` widens the morsel's lanes into `bits_buf` (the all-ones lane becoming the type's null, with the morsel's null bitmap set from the lanes) and a column scan widens the requested rows into its fixed scratch (`vec/fill.h` serves all three encodings), so compiled expressions, filters, aggregates, group keys and sorts over a Packed column decode one morsel at a time. A lone Packed group key takes its bounds from the header, skipping the min/max prescan of the direct-index strategy. Sums, extremes, comparisons with an atom (a lane-range test into Bits), `+`/`-` of a constant (a moved base) and sorts over narrow lanes read the lanes directly instead.

A Dict vector (codes into a sorted dictionary, `vec/vdict.h`) is the fourth encoding `vec/fill.h` serves: the morsel iterator and the column scans look the morsel's codes up in the dictionary into the same scratch (the all-ones code becoming the type's null), so the compiled expressions, filters, aggregates and group keys decode one morsel at a time, and a float sum adds the rows in the plain kernel's order. A comparison node with an atom (`OP_EQ` .. `OP_GE`) and an `OP_IN` node evaluate once over the dictionary and answer each row by its code: Bits for a visible node, bytes for an interior one. A visible unary node, or one with an atom, gives a Dict of the answers over the dictionary; an `OP_IF` with a Dict branch and an atom one gives a Dict with the atom added to the dictionary. Inside a fused expression a Dict register is loaded through its dictionary, converted once to the register's lanes and kept on the bound source, and chunk zones skip morsels as for a plain column. A binary arithmetic node of a Dict and another column generates each morsel's rows of both into the task's scratch and runs the typed range kernel on them, skipping the morsels a prior `where:` conjunct dropped. The key columns of a window join are read through their `grouped` / `parted` index when they carry one, and through a plain copy made for the join otherwise. Sorts, `distinct`, `group` and the gathers of filters, sorts and joins read and write codes over the shared dictionary.

A Gather vector (the rows of a source at positions, `vec/gather.h`) is the fifth: the morsel iterator and the column scans read the morsel's positions (generated when they are Range or Packed) and the source's rows at them through the source's own encoding into the same scratch, so the expressions, filters, aggregates and group keys over a Gather column never materialise it. The final compaction of a filtered select (`sel_compact_gather`, called by `ray_execute` when a selection is left over) builds the selection's positions once, straight from the rowsel (a Range for one run, Packed lanes otherwise, never an `int64` row list), and hands out each kept column the Gather policy admits as a Gather over them (a projection computed for the select too when the selection keeps all but an eighth of the rows: the compacted copy would be the projection again, alive beside it while it is made); the other columns are compacted from the same positions in their own encodings, and a STR, list, parted or generation-2 column sends the compaction down the row-list path as before. Interior nodes that want contiguous rows (the `sel_compact` at a sort, a window, a pivot or a join boundary) keep compacting to plain columns. Join outputs gather each side through its own positions vector, an outer row a null position.

A Delta vector (a base per 128-row block and narrow lanes, `vec/delta.h`) is the sixth: the morsel iterator and the column scans decode the morsel's blocks into the same scratch (eight blocks a morsel, each a widened lane loop), so the expressions, filters, aggregates and group keys over a Delta column never materialise it. A filter on a sorted Delta column is a contiguous run found by binary search over the blocks, and the final compaction of a filtered select builds a Delta of the kept rows straight from the positions (a run of rows a block at a time) instead of a Gather over the source.

A Dict with sub-byte codes and a Runs vector (`vec/vdict.h`, `vec/runs.h`) are the seventh and eighth: the morsel iterator and the column scans generate their rows into the same scratch (a 16-entry table per code, a run cursor), the compiled expressions load a sub-byte Dict register through its dictionary, and a filter over a Runs column (`(in sym ...)` on a table sorted by symbol) evaluates the comparison once per run and writes whole runs of the selection; the final compaction of a filtered select keeps a Runs column as Runs (searching the selection's ascending positions once per run touched) and sub-byte codes as sub-byte codes.

**Bits results.** A node whose value is handed to the user (the result of a call, a projected or updated column; `OP_FLAG_VISIBLE`) emits a boolean result as Bits: the kernel computes a block of rows as bytes into a buffer, then packs that block into the result's words and segment summaries while it is still in cache (`ray_bits_build`, `vec/bits.h`). Interior nodes keep bytes for the nodes that consume them.

**Packed results.** The same rule chooses Packed (`vec/packed.h`) for a visible result whose bounds are known before it is written: a clock or calendar part (`OP_EXTRACT`, a block of answers made in a buffer and written as lanes while in cache), the aggregates of a visible `OP_GROUP` whose answers are bounded for free (`count` by the row count, `sum` / `min` / `max` / `first` / `last` by a Packed, Range or Const input's stats; `agg_out_new` in `ops/agg_engine.c`, its lanes written as each group finalizes) and a projected `+` / `-` / `div` / `%` of a Packed column and a constant. The root of a `select` is visible; a group that feeds a later node of the same query is not, and keeps plain columns.

### Expression Compilation (Fused Execution)

Element-wise operation subtrees are compiled to flat bytecode at **execution time** — not as an optimizer pass. The executor (`exec.c`) calls `expr_compile()` for every element-wise subtree it encounters; the group executor (`group.c`) additionally calls it for aggregate input expressions.

`expr_compile` walks the DAG rooted at a node and emits a flat instruction sequence:

- **Registers**: up to 16 slots (`EXPR_MAX_REGS`), each holding a typed lane — `REG_SCAN` (column slice), `REG_CONST` (broadcast scalar), or `REG_SCRATCH` (computed intermediate).
- **Instructions**: up to 48 opcodes (`EXPR_MAX_INS`) covering arithmetic, comparisons, casts, and logical operations.
- **Morsel evaluation**: the compiled program is evaluated one morsel at a time (1024 rows) in per-worker, arena-allocated scratch buffers. No full-length intermediate vectors are materialized.
- **Parallelism**: eligible compiled subtrees can dispatch data-parallel ranges across worker threads, each processing its own morsel slice. A common minimum is 65,536 rows (`RAY_PARALLEL_THRESHOLD`); the chosen operator, available workers and dispatch-safety guards also determine whether work runs in parallel. This does not parallelize arbitrary Rayfall callbacks.
- **Parted-segment aware**: for partitioned tables, column pointers are rebound per segment at evaluation time — zero-copy, no gather.

**Null handling.** Nullable integer columns are sentinel-normalized at morsel load: `NULL_I32`/`NULL_I16` are widened to `NULL_I64` in `i64` lanes, or to `NaN` in `f64` lanes. Per-instruction null-aware kernel variants are selected at compile time (sentinel-checking `i64` arithmetic and comparisons, sentinel-mapping casts). F64 `NaN`-nulls propagate through arithmetic natively. Output vectors carry `RAY_ATTR_HAS_NULLS` conservatively. Null-free programs compile to the identical instruction stream as non-nullable inputs — no null checks on the fast path.

!!! note "Fallback conditions"
    `expr_compile` bails to recursive per-op evaluation when: the column type is `RAY_STR`, the column is a view (`RAY_VENC_VIEW`), the column is `MAPCOMMON` or a `FILE`-domain `SYM`, the constant is a null literal, a scalar-broadcast length would mismatch, register or instruction limits are exceeded (> 16 regs / > 48 instructions), the traversal stack depth exceeds 64, the graph has > 4096 nodes, a nullable program hits an instruction without a null-aware kernel variant (e.g. `F64 AND/OR/NOT`), or the operation is `OP_IDIV`.

## Selection Bitmaps

Filters in Rayforce produce `RAY_SEL` bitmaps instead of materializing filtered vectors. A selection bitmap is a compact bit-vector with per-morsel metadata that enables three-tier processing:

| Segment Flag | Meaning | Processing |
|---|---|---|
| `RAY_SEL_NONE (0)` | All bits zero | Skip entire morsel — zero cost |
| `RAY_SEL_ALL (1)` | All bits one | Process without bitmap check |
| `RAY_SEL_MIX (2)` | Mixed bits | Check per-row bitmap |

The selection bitmap layout in memory:

```c
/* RAY_SEL block layout (at ray_data offset 0): */
ray_sel_meta_t  meta;          /* total_pass, n_segs (16 bytes) */
uint8_t        seg_flags[];   /* NONE/ALL/MIX per morsel       */
uint16_t       seg_popcnt[];  /* passing row count per morsel   */
uint64_t       bits[];        /* 1024 rows / 64 bits = 16 words per morsel */
```

This three-tier scheme means that fully-passing or fully-failing morsels (which are common in practice) incur no per-row overhead. Only the `MIX` segments require bitmap checking.

## Parallelism

### Thread Pool

Rayforce uses a global thread pool (`ray_pool_t`) for eligible vector builtins and query operators. Many kernels use `RAY_PARALLEL_THRESHOLD` (64 * 1024 = 65,536) elements as a minimum and batch `RAY_DISPATCH_MORSELS` (8) morsels to amortize scheduling overhead. Eligibility and dispatch geometry are operator-specific; worker availability and safety guards (including avoiding nested dispatch) can keep work serial even above a size threshold.

This is **kernel parallelism**, not automatic parallel evaluation of language functions. `map` and `pmap` currently invoke their callbacks sequentially on the caller's VM; `pmap` is an alias for `map`. A builtin or query inside a callback may itself use eligible parallel kernels. Increasing `-c` does not turn an interpreted parameter sweep into concurrent lambda calls. See [Higher-order functions](../language/math.md#pmap-f-x) and [Multiple Instances](../guides/instances.md).

Each dispatch splits its tasks into one contiguous range per worker (the main thread included); a worker runs its range in order and, once it is empty, steals half of another worker's remaining range from the tail, so an idle thread never waits on a busy one and the rows a worker touches are sequential. Tasks of one dispatch may therefore run in any order and on any worker: operators place results by task index, and any early stop (a `take:` cutoff, a top-N bound) is derived from row positions or values, never from "the earlier tasks have run". The scheduler is selected once at pool creation (`RAY_POOL_STEAL`, default `1`; `0` restores the shared claim cursor for A/B comparison) and `RAY_POOL_TRACE=1` prints the own-versus-stolen task histogram per worker to stderr at pool destroy; see [REPL Reference](../language/repl.md#environment-variables).

The default pool has one thread per CPU of the process affinity mask (Linux; the online CPU count elsewhere), or per CPU of a cgroup CPU quota, rounded up, when that is smaller. Threads are not tied to CPUs: the scheduler places them within the mask.

### Radix-Partitioned Hash Join

Hash joins use adaptive radix partitioning to ensure each partition's hash table fits in L2 cache. The number of radix bits adapts between `RAY_JOIN_MIN_RADIX` (2, producing 4 partitions) and `RAY_JOIN_MAX_RADIX` (14, producing 16K partitions) based on input size, targeting a per-partition working set of `RAY_JOIN_L2_TARGET` (256 KB).

The join pipeline:

1. **Partition** — Radix-partition both inputs by hash key bits
2. **Build** — Build per-partition hash tables (each fits in L2). For inner joins, the executor selects the build side at runtime using actual materialized row counts: the smaller input becomes the build side, keeping hash tables as compact as possible. LEFT, FULL, and ANTI joins always build on the right to preserve left-row semantics. The small-input (chained) path also always builds on the right. During the per-partition open-addressing build, the executor tracks per-key duplicate counts; when a single key exceeds the duplication threshold (`RADIX_DUP_RUN_MAX = 512`), it abandons the radix attempt and re-runs the whole join through the chained hash table, which is O(n) regardless of duplication. No join (INNER, LEFT, or FULL) can degrade to quadratic build cost on a skewed key.
3. **Probe** — Probe partitions in parallel across worker threads. Inner-join output order is partition- and thread-dependent; it is not guaranteed to be stable.

### Group-By Aggregation

Grouped aggregates run on the parallel aggregation engine, which picks a strategy from the key columns and the aggregates:

- **Dense direct index** — integer, temporal, and symbol keys whose value ranges pack into a bounded slot space (a group id is the mixed-radix offset of the key tuple, no hashing). Composite keys whose raw ranges multiply out too far are first *compacted*: one parallel pass records the codes each key actually uses, and the plan maps each key through a code-to-component table. This matters for symbol keys, which share one domain and therefore interleave their codes with every other symbol column's.
- **Task-local slabs** — each task accumulates into its own dense slab, merged once at the end. The number of replicated slabs is bounded by the last-level cache: every task updates random slots of its slab, so once the slabs together outgrow the cache each update misses to memory and more tasks make the query slower. The engine reads the cache size at startup (`ray_cache_llc_bytes`) and keeps replicated slabs within three quarters of it; when fewer than three slabs fit, it switches to partition ownership.
- **Partition ownership** — rows are scattered by slot into partitions that each own a cache-sized slab; every group is reduced exactly once, with no merge. Used for large dense domains and for shared extrema that concurrent updates handle directly.
- **Radix** — unbounded integer or symbol keys (many-million-group inputs) are hash-partitioned and reduced per partition.
- **Shared directory** — float, string, GUID, and list keys use a shared parallel key directory.

Without an explicit ordering clause, full grouped results can follow the selected
strategy's group order. Use `asc:` or `desc:` when result positions matter.
A strategy that cannot allocate its tables falls back to another one (the
dense routes to the hash route, a per-partition group to the flattened
table), so a failed allocation can change the order of the groups and, by
summing in another order, the last bits of a float aggregate; the groups and
their values are otherwise the same.
After a sort, groups that tie on the sort keys are meant to come in
first-seen order. For integer, temporal and symbol group keys that is not
guaranteed yet: the engine may emit such groups in key order
([#1678](https://github.com/RayforceDB/rayforce/issues/1678)). Add the group key
as a last sort key when the order of ties matters.
A computed key (`by: (% v 3)`, `by: (xbar t 60)`) or a name holding a vector is
evaluated into a column first and grouped as its by-dict spelling
`by: {k: (% v 3)}` is, and an unordered `take:` keeps the first groups seen
whatever the spelling. An xbar key with a literal bucket is grouped on its
quotient `(div x b)`, whose range is the bucket count, and comes back as its
buckets; its full result is in that dense strategy's order. A key that reads
other rows (a running function such as `(deltas k)`) is evaluated over the
whole table and grouped the same way when the select has no `where:`; under a
`where:` it keeps the legacy grouping, in key order.

Arithmetic over aggregates (`(- (max v1) (min v2))`, `(pow (pearson_corr a b) 2)`) is decomposed at compile time: the aggregates run as hidden slots inside the same group pass, and the outer expression is evaluated once over the grouped result. This applies to any number of keys and to binary aggregates. The exception is an aggregate whose argument has no DAG node, such as a global vector indexed by a column (`(first (at V i))`) or a DATE plus an integer: then the whole output, wrapper included, is evaluated per group, as the lone aggregate is, so a helper in the wrapper runs once per group.

Ordered top-N clauses (`desc: c take: 10`, `asc: m take: 5`) are selected inside the strategies: radix partitions and dense finishes finalize the ordering aggregate to one value per group in parallel, keep a bounded candidate set each, take the threshold from the union, and emit only the kept groups (ties included), so a 10M-group query never materializes 10M output rows. Routes that emit every group trim afterwards with the same decision. An unordered `take: N` emits the first N groups in first-seen order; on the dense task-local path that is a selection of the N smallest first rows. The grouped count-distinct rewrite (group by key and value, then count per key) counts every group in key order and then picks the first N seen: a short scan from the first selected row finds them when N is small, otherwise every group's first row is found in parallel and the groups are sorted by it. Under a `where:` the group reads the row selection in place, so it finds the first N groups among the kept rows without first copying the table's columns. Over a table in memory or a splayed one, a `where:` that reads only its own row (comparisons and arithmetic over the table's columns) is not first run over every row: the route tests it at the rows its scan for the first N groups reads, then at the rows of those groups, so the take costs about what it costs without the `where:`. A `where:` that keeps fewer than half of the first rows, a key with fewer groups than the take within its first rows, or any shape the route declines runs the `where:` over the table as before. The exception is a sparse `where:` under a computed input: the group first gathers just the columns it reads, then groups the dense survivors. A `where:` on the single key of a parted table is normally applied to the grouped result; with an unordered take it filters the rows instead, so the take still bounds the group. The radix full path restores first-seen order with a scatter, count and compaction that are all dispatched across the pool.

### Per-Thread Heaps

Each worker thread has its own heap (`heap_id` in the pool header). Vectors allocated during parallel execution are tagged with their owning heap via the pool they reside in. Cross-heap frees are deferred to a lock-free LIFO and reclaimed when the owning heap flushes. See [Memory Model](memory.md) for details.

## Full Pipeline Example

A complete example showing all three phases for a filtered aggregation query:

```c
/* Table: trades with columns price (F64), qty (I64), sym (SYM) */
ray_graph_t* g = ray_graph_new(trades);

/* Phase 1: Build DAG */
ray_op_t* price = ray_scan(g, "price");
ray_op_t* qty   = ray_scan(g, "qty");
ray_op_t* sym   = ray_scan(g, "sym");

/* Compute notional = price * qty */
ray_op_t* notional = ray_mul(g, price, qty);

/* Filter: price > 50.0 */
ray_op_t* pred = ray_gt(g, price, ray_const_f64(g, 50.0));
ray_op_t* filt = ray_filter(g, notional, pred);

/* Group by sym, sum notional */
ray_op_t* keys[] = {sym};
uint16_t agg_ops[] = {OP_SUM};
ray_op_t* agg_ins[] = {filt};
ray_op_t* grouped = ray_group(g, keys, 1, agg_ops, agg_ins, 1);

/* Phase 2+3: Optimize and execute */
ray_t* result = ray_execute(g, grouped);

/*
 * What the optimizer does:
 *  1. Type inference: price=F64, qty=I64, notional=F64, pred=BOOL
 *  2. Constant folding: const 50.0 stays (already constant)
 *  3. Predicate pushdown: filter moves below the multiply
 *  4. DCE: removes any dead intermediate nodes
 *  At execution time, expr_compile fuses SCAN(price) -> GT(const) into
 *  a single flat bytecode pass over each 1024-row morsel.
 */

ray_graph_free(g);
```
