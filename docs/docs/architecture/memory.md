# Memory Model

!!! note "No system allocator"
    Rayforce never calls `malloc`, `calloc`, `realloc`, or `free`. All allocation goes through `ray_alloc` / `ray_free` (general) or `ray_arena_alloc` (bulk short-lived). Only allocator internals may use `ray_sys_alloc` / `ray_sys_free`.

## The ray_t Block Header

Every object in Rayforce — atoms, vectors, lists, tables — begins with a 64-byte `ray_t` header: exactly one cache line. Data follows immediately at byte 64 via a flexible array member (`data[]`). The size is fixed at compile time (`RAY_HDR_SIZE` = 64, enforced by `_Static_assert(sizeof(ray_t) == RAY_HDR_SIZE)`).

```c
typedef union ray_t {
    /* Allocated: object header — one cache line, payload at +64 */
    struct {
        /* Bytes 0-15: per-type inline bytes / vector statistics slot */
        union {
            uint8_t  b16[16];
            struct { int64_t stat_lo, stat_hi; };
            struct { double  stat_flo, stat_fhi; };
        };
        /* Bytes 16-31: operands (slice: parent / offset) */
        union {
            struct { ray_t* slice_parent; int64_t slice_offset; };
            struct { void* op_a; uint64_t op_b; };
            struct { ray_t* sc_index; ray_t* sc_decoded; }; /* RAY_SIDECAR */
        };
        /* Bytes 32-39: context pointer, meaning depends on type */
        union {
            void*                    ctx;
            ray_t*                   str_pool;     /* RAY_STR            */
            struct ray_sym_domain_s* sym_domain;   /* RAY_SYM            */
            int64_t                  link_target;  /* RAY_ATTR_HAS_LINK  */
            struct ray_file_map_s*   file_map;     /* mmod 3 pools       */
        };
        /* Bytes 40-47: the sidecar (RAY_SIDECAR) or NULL */
        ray_t*   side;
        int8_t   type;       /* negative=atom, positive=vector, 0=LIST   */
        uint8_t  attrs;      /* attribute flags                          */
        uint8_t  enc;        /* physical encoding; 0 = plain             */
        uint8_t  order : 6;  /* block order (size = 2^order)             */
        uint8_t  mmod  : 2;  /* memory mode                              */
        uint32_t rc;         /* reference count (0=free)                 */
        union {
            int64_t  i64;    /* I64/SYMBOL/DATE/TIME atom                */
            double   f64;    /* F64 atom                                 */
            ray_t*   obj;    /* pointer to child                         */
            struct { uint8_t slen; char sdata[7]; }; /* SSO string       */
            int64_t  len;    /* vector element count                     */
        };
        uint8_t  data[];     /* element data (flexible array)            */
    };
    /* Free: buddy allocator block */
    struct {
        ray_t* fl_prev;
        ray_t* fl_next;
    };
} ray_t;
```

### 64-byte header layout

| Bytes | Field | Purpose |
|---|---|---|
| 0-15 | `b16` | Per-type inline bytes. Vectors: a slot for statistics (`stat_lo`/`stat_hi`, or `stat_flo`/`stat_fhi` for floats); a Bits vector keeps its number of true rows in `stat_lo`, a Range or Const vector its minimum and maximum, a Packed vector the bounds of its non-null rows, a Dict vector its dictionary's first and last values. Atoms: the typed-null bit (`b16[0] & 1`). Other objects keep small raw fields here (builtin name, DAG opcode, string-pool dead bytes). While a block is free, the allocator's `fl_prev`/`fl_next` links. Vector null state lives in type-correct sentinel values plus the `RAY_ATTR_HAS_NULLS` hint, not in a separate bitmap. |
| 16-31 | `op_a` / `op_b` | Operands of the encoding. For a view (`enc = RAY_VENC_VIEW`) these are `slice_parent` / `slice_offset`; for a Stored vector (`enc = RAY_VENC_STORED`, a compressed column read in place) `op_a` is the column's refcounted handle, shared by header copies; for a Range (`RAY_VENC_RANGE`) they are its start and step, for a Const (`RAY_VENC_CONST`) the value's element bytes, for a Packed vector (`RAY_VENC_PACKED8/16/32`) `op_b` is the base its lanes add to, for a Dict vector (`RAY_VENC_DICT8/16/32`) `op_a` is its dictionary (`enc_dict`), one reference held and taken again by header copies; for a Gather (`RAY_VENC_GATHER`) `op_a` / `op_b` are its source and positions (`enc_src` / `enc_pos`), a reference held on each; for a Delta (`RAY_VENC_DELTA`) `op_a` holds its order flags (and a window's skipped rows) and `op_b` its lane bytes (a window's first parent block), a window's parent sitting in `ctx` with one reference. |
| 32-39 | `ctx` | Type-dependent context: the symbol domain (`sym_domain`) for `RAY_SYM` vectors, the string pool (`str_pool`) for `RAY_STR` vectors, the target table (`link_target`) for linked columns, the shared file mapping (`file_map`) for `mmod = 3` blocks. |
| 40-47 | `side` | Vectors and tables: the sidecar, or NULL. The sidecar holds the attached accelerator index and a decoding vector's (Stored, Bits, Range, Const, Packed, Dict, Gather, Delta, Runs) pinned decode (see [Sidecar](#sidecar)); read the index with `ray_vec_index(v)`. |
| 48 | `type` | Signed byte: negative = atom, 0 = LIST, 1-13 = vector types (BOOL through STR), 16 = TIMESPAN, 96 = SIDECAR, 97 = INDEX, 98 = TABLE, 99 = DICT, 100-103 = function types, 127 = ERROR. 15 is unused: a compressed column has its element type and the Stored encoding. |
| 49 | `attrs` | Attribute flags: `RAY_ATTR_ARENA` (arena-allocated, retain/release are no-ops), sorted flag, `RAY_ATTR_HAS_NULLS`, `RAY_ATTR_HAS_LINK`. Whether an index is attached is not a flag: it is a non-NULL `side`. |
| 50 | `enc` | Physical encoding of the payload: `RAY_VENC_PLAIN` (0), `RAY_VENC_CODES8/16/32` (1-3, a `RAY_SYM` vector's 1/2/4-byte index width; a 64-bit one is plain), `RAY_VENC_VIEW` (0x40, a slice; its low two bits repeat the parent's Codes width) `RAY_VENC_STORED` (0x44, a compressed column read in place; its low two bits are a `RAY_SYM` column's Codes width) `RAY_VENC_BITS` (0x48, a `RAY_BOOL` vector one bit per row: the payload holds the bit words and per-segment summaries, not one byte per row), `RAY_VENC_RANGE` (0x4C), `RAY_VENC_CONST` (0x50), `RAY_VENC_PACKED8/16/32` (0x54-0x56, narrow lanes over a base), `RAY_VENC_DICT8/16/32` (0x58-0x5A, codes into a dictionary), `RAY_VENC_GATHER` (0x64, the rows of a source at positions; no payload) or `RAY_VENC_DELTA` (0x60, a frame of reference per 128-row block: a block directory then 0 to 8-byte lanes, a block's common step in its directory entry), `RAY_VENC_DICTB1/2/4` (0x5C-0x5E, a Dict with 1, 2 or 4-bit codes), `RAY_VENC_RUNS` (0x68, run ends then one value per run). Values at or above `RAY_VENC_NONRESIDENT` (0x40) keep no elements in the payload; Stored, Bits, Range, Const, Packed, Dict, Gather, Delta, Dict sub-byte and Runs are the decoding encodings (`RAY_VENC_DECODES`), whose `ray_data()` is a pinned decode. See [Physical Encodings](../data-types/index.md#physical-encodings). |
| 51 | `order:6` / `mmod:2` | Buddy allocator block order (block size = 2^order bytes, range 6..38: 64 bytes to 256 GB) and memory mode: 0 = heap, 1 = file memory-mapped, 2 = borrowed (freeing does nothing), 3 = file memory-mapped and shared through `file_map`. On disk this byte holds the column file format instead (see [Storage](../storage/index.md)). |
| 52-55 | `rc` | Reference count. 0 = free block. Incremented by `ray_retain`, decremented by `ray_release`. |
| 56-63 | `i64 / f64 / len` | For atoms: the value itself (up to 8 bytes, or 7-byte SSO string). For vectors: element count. For lists/tables: child count. |
| 64+ | `data[]` | Element array. Layout depends on type: contiguous typed elements for vectors, `ray_t*` pointers for lists/tables. |

Pointer fields (`op_a` as a pointer, `ctx`, `side`, the free-list links) are runtime-only: column writers zero them on disk and loaders rebuild them. Value fields are data: a column file of a Bits, Range, Const, Packed or Dict column keeps its statistics (bytes 0-15) and operands (16-31: start and step, the value, the base) as written, and its index marker then sits in the `side` word (see [Storage](../storage/index.md#columnar-files)).

### Sidecar

Runtime state that hangs off a vector or table lives in a sidecar: a header-only, reference-counted block of type `RAY_SIDECAR` (96) that the owner's `side` field points at. Its slots:

| Slot | Bytes | Holds |
|---|---|---|
| `sc_index` | 16-23 (`op_a`) | The attached accelerator index (`RAY_INDEX`), or NULL. |
| `sc_decoded` | 24-31 (`op_b`) | A Stored or Bits vector's pinned whole decode (for Stored, one reference to the column's cached decode; for Bits, its rows as one byte each), published by `ray_data()` on first use (by compare-and-swap: racing first calls publish one) and released with the sidecar. NULL until then, and for every other vector. |
| `b16` | 0-15 | Reserved for exact null and distinct counts. |

- **Sharing.** A header copy (`ray_alloc_copy`, `ray_cow`) shares the sidecar by taking a reference, so both copies see one index. A sidecar is never changed while shared: attaching an index to a vector whose sidecar has other holders gives that vector a fresh sidecar.
- **Mutation.** A write to a vector drops its sidecar reference whole (`ray_vec_side_drop`): the index, and any decode, describe the old contents. Other holders keep theirs.
- **Lifetime.** The sidecar goes when its last holder does, releasing its index. An index mapped from a column file's index region (`mmod = 1`) is not released: it ends with the column's mapping.
- **Tables.** A table's keyed-upsert map rides the table's sidecar the same way; a copied table starts without one.
- **Pinned decode.** `ray_data()` on a Stored, Bits, Range, Const, Packed, Dict (either code kind), Gather, Delta or Runs vector decodes it and pins the decode through one shared helper, `ray_side_pin` (`mem/heap.h`): it creates a sidecar when the vector has none (the index slot NULL) or publishes into the one it has, by compare-and-swap, and a racing caller that loses drops its own decode. The reference the sidecar holds keeps the decode out of the statement-boundary trim, which drops only decodes nothing else retains, so the pointer `ray_data()` returned stays valid while the vector lives. A copy of the header made before the first `ray_data()` has no sidecar yet: its own first call pins a decode of its own (for Stored, the same cached one). Every pin is counted per encoding (`ray_enc_decodes`, the language's `.sys.decodes`), so the paths that still decode an encoding instead of reading it in place can be found.
- **Views** never carry a sidecar, and nothing writes one to disk.
- **Footprint.** `ray_shallow_bytes` charges a vector for its sidecar block and the index's own blocks (a Stored vector also for its file mapping); `ray_retained_bytes` and `.mem.objsize` walk through the sidecar, the pinned decode included. A Bits vector's own block is its header and bit payload: every size (`ray_alloc_copy`, `ray_block_size`, `.mem.objsize`) comes from that layout, not from `len` bytes.

- **Boolean results.** Every boolean vector an operation hands back is Bits (see [Physical Encodings](../data-types/index.md#physical-encodings)), so a comparison over n rows holds n/8 bytes of words plus about n/512 bytes of segment summaries instead of n bytes: `(> v 50)` over 100 million rows is about 12.7 MB rather than 100 MB. Producers pack each block of rows as they compute it; no byte-per-row result is allocated first. A consumer that cannot read Bits gets the pinned byte decode (above), which costs the n bytes once more for the vector's lifetime; `.sys.decodes` shows when that happens. A few consumers that need random access over a whole Bits operand (a multi-key sort, a group key on the serial strategy, an element-wise op the word kernels do not cover) read a byte copy made for that operation only and freed with it, never pinned. Debug builds check, when a Bits vector with a pinned decode is freed, that nothing wrote into the decode (a writer must `ray_cow` first).

- **Header-only vectors.** A Range (an integer sequence: start and step) and a Const (one value, `len` times) have no payload: the header is the whole vector, 64 bytes whatever the length, and every size (`ray_alloc_copy`, `ray_block_size`, `.mem.objsize`) says so. `(til 100000000)` is 64 bytes rather than 800 MB; `(take 7 100000000)` the same. Arithmetic with a constant, slices, reversal and sorting keep them header-only, and the reductions, comparisons and lookups answer from the header (see [Physical Encodings](../data-types/index.md#physical-encodings)). A consumer that needs the rows as an array gets the pinned decode (above), which costs the full plain size once for the vector's lifetime; `.sys.decodes` counts it under `range` and `const`. Debug builds run the same check as for Bits when a Range or Const with a pinned decode is freed.

- **Narrow lanes.** A Packed vector holds an integer vector as 1, 2 or 4-byte lanes over a base (the all-ones lane null), so its payload is `len` × the lane width: `(rand 100000000 10)` takes 100 MB rather than 800 MB, and the positions `where`, `iasc` or `group` hand out over 100,000,000 rows take 4 bytes each rather than 8. Every size (`ray_alloc_copy`, `ray_scratch_realloc`, `ray_block_size`, `.mem.objsize`) comes from the lanes, never from `len` × the type's width. Sums, extremes, comparisons, sorts, `distinct`, `group`, gathers and arithmetic with a constant read the lanes in place, and scans decode one morsel at a time (see [Physical Encodings](../data-types/index.md#physical-encodings)); any other consumer gets the pinned decode, which costs the full plain size once for the vector's lifetime and is counted under `packed` in `.sys.decodes`. Writers (`ray_cow`, and through it `alter`, `update`, `upsert` and the in-place column paths) turn a Packed vector into a plain copy first; debug builds check, when a Packed vector with a pinned decode is freed, that nothing wrote into the decode.

- **Dictionary codes.** A Dict vector holds a column of few distinct values as 1, 2 or 4-byte codes into a dictionary (`op_a`), so its own payload is `len` × the code width and the dictionary, a small plain vector, is shared by every vector gathered, sorted, filtered or sliced from it: a loaded 9,400,000-row price column of 9,000 values is 18.8 MB of codes, and the `xasc` of its table gathers codes, keeping that size in memory. Sizes count the codes (`ray_alloc_copy`, `ray_scratch_realloc`, `ray_block_size`); `.mem.objsize` and the retained walk add the dictionary once. The header copies take a reference on the dictionary and the free releases it. Comparisons, `within` and `in` answer once per dictionary entry; sums, extremes, sorts, `distinct` and `group` read the codes in place (see [Physical Encodings](../data-types/index.md#physical-encodings)); any other consumer gets the pinned decode, counted under `dict`.
- **Gathered rows.** A Gather vector (`vec/gather.h`) is the rows of a source at a positions vector, both referenced, no payload: a filtered select, a join side, a positional `at` or a sort of a Gather hands out its columns as Gathers over one shared positions vector instead of copying each column, so a 9,400,000-row filter of eight 8-byte columns costs one 4-byte positions vector (38 MB) instead of 600 MB. Sizes count the header alone (`ray_alloc_copy`, `ray_block_size`, `objsize`); `.mem.objsize` and the retained walk add the source and the positions once, since the Gather keeps both alive. That is the lifetime risk: a Gather pins its whole source, so the producers hand one out only when the result keeps at least an eighth of the source's rows and has at least 4,096 of them, and a filtered select only over a column that outlives the query or under a selection that keeps all but an eighth of the rows (the compacted copy of a projection would be the projection again, both alive while it is made); otherwise the rows are compacted (see [Physical Encodings](../data-types/index.md#physical-encodings)). Header copies take a reference on both; the free releases them; a write (`ray_cow`) gives a plain copy.
- **Block frames.** A Delta vector (`vec/delta.h`) holds a sorted or nearly sorted integer column (a time column after a sort) as a base per 128-row block and lanes of the least width over it, so a nanosecond time column sorted by time takes about 4 bytes a row instead of 8. Its payload is a 16-byte directory entry per block, the lanes and an 8-byte pad, and every size (`ray_alloc_copy`, `ray_block_size`, `objsize`) comes from that layout (`ray_delta_size`), never `len` × the element. A slice is a window: a header with no payload whose parent (`ctx`, one reference) holds the blocks, sized as a header alone; `.mem.objsize` and the retained walk add the parent once. Header copies take a reference on it; the free releases it; a write gives a plain copy.
- **Sub-byte codes and runs.** A Dict of at most 16 values may hold 1, 2 or 4-bit codes (`RAY_VENC_DICTB*`, `vec/vdict.h`): its payload is whole 64-bit words of codes, sized by `ray_vdictb_bytes`, and it shares the dictionary reference handling of a byte-code Dict (`ray_is_dict_any`). A Runs vector (`vec/runs.h`) is its runs' end rows and values, sized by `ray_runs_bytes` (16 bytes a run for 8-byte values): a 5-million-row sorted symbol column of 400 symbols is 6.4 KB. Both own their payloads (no child references but a Dict's dictionary); kernels that want byte codes read a transient made for the call (`ray_vdictb_widen`, `ray_runs_dict`: one or two bytes a row), never a pinned decode.
- **Strings.** A string Dict's dictionary is a plain string vector with a pool of its own; the Dict shares that pool in `ctx` (one reference, released with it), so its rows are the dictionary's descriptors and any reader that resolves a descriptor against its vector's pool reads the right bytes. A string Gather shares its source's pool the same way: a filtered string column of 9,400,000 rows costs its positions (4 bytes a row) and no copy of a string. Their pinned decodes are descriptors over the same pool.
- **Sum stat.** An integer Packed, Dict, Runs or Delta vector may carry the exact sum of its non-null rows in a header word its encoding leaves free (Packed `op_a`, Dict and Runs `op_b`, Delta its tail pad), so `sum` and `avg` answer without reading rows (see [Physical Encodings](../data-types/index.md#sum-stat)).
- **Working memory of a query.** `.mem.ts` reports a query's peak of live heap bytes, and the stages keep it near what their inputs and results need. A pivot aggregates through the group engine (state per group, not a copy of every row's keys and values) and then spreads the groups into the wide table. A select computes a projection over the rows its `where:` keeps when that is under a quarter of them (the columns it reads compacted first; a conditional and an `in` with a constant set count as row-wise), and a keyless aggregate select does the same; one with no surviving row evaluates its expressions over a single row under an empty selection, keeping its one row of empty aggregates. A group evaluates an expression named by several aggregates (`(max (- ask bid))`, `(min (- ask bid))`) once. A window reads its function inputs only after its sort, releases its key copies and the sort's first index buffer once the partitions are found, and grows its partition offsets as it finds them. A table sort reads a Gather key, or a Packed or Dict key among several, through a plain copy made for the sort (never a decode pinned on the column), released once the output rows are gathered. An as-of join builds the right side's null mask only when a right key can hold a null. The index-slice group engine shares a worker's scratch between the aggregates that read one column, and its streaming reduce decodes an encoded input once before its tasks run.

!!! note "Dual-use union"
    When a block is free, bytes 0-15 (`b16`) are reused as `fl_prev`/`fl_next` free-list pointers. The buddy allocator chains free blocks through these fields without any additional bookkeeping memory.

## Buddy Allocator

The primary allocator uses a classic buddy system with order-based free lists. Block sizes are powers of two, ranging from order 6 (64 bytes, exactly one `ray_t` header with no payload) to order 38 (256 GB). An object needing `data_size` payload bytes gets order `ceil(log2(64 + data_size))`, never less than 6: a 3-element I64 vector (64 + 24 = 88 bytes) lands in an order-7 (128-byte) block.

### Allocation

1. Compute the minimum order that fits the requested size + 64-byte header
2. Search the free list for that order
3. If empty, try the next larger order and split the block, placing the unused half on the lower-order free list
4. Repeat until a block is found or allocation fails

### Deallocation

1. Check if the buddy block (the other half of the parent) is also free
2. If so, remove the buddy from its free list and coalesce both halves into a single block of order+1
3. Repeat coalescing until the buddy is not free or maximum order is reached
4. Place the final block on the appropriate free list

Constants governing the allocator:

```c
#define RAY_ORDER_MIN       6   /* minimum block: 64 bytes  */
#define RAY_HEAP_MAX_ORDER  38  /* maximum pool: 256 GB     */
```

### File-Backed Pool Fallback

Pools are normally backed by anonymous `mmap` — fast, lazy-committed by the kernel, bounded by RAM + swap. When the OS refuses an anon allocation (typically because RAM + swap can't cover the requested chunk right now), the buddy allocator falls back to a **file-backed** mmap pointed at a tempfile in the heap's configured swap directory. Dirty pages flush to the backing file on page-out, so fresh in-memory allocations — including a single huge vector like `(til 10000000000)` — can grow beyond physical RAM as long as the swap filesystem has room.

The fallback is transparent to every `ray_alloc` caller. Pages never written stay as holes in the sparse backing file, so the over-allocate-and-trim alignment trick costs zero real disk space; only the pages you actually touch consume disk pages. On heap teardown the fd is closed and the tempfile is unlinked, so the swap directory doesn't accumulate orphans.

- **Configurable swap directory.** The directory is resolved as `RAY_HEAP_SWAP` → `TMPDIR` → `/tmp`. `/tmp` is the default rather than the working directory, which may be read-only or shared. Trailing slash is added automatically. The chosen directory must exist and be writable by the running process.
- **Tempfile naming.** Pools use `rayheap_<pid>_<heap_id>_<counter>.dat`, direct blocks `raydirect_<pid>_<heap_id>_<counter>.dat`. The pid keeps processes of one PID namespace apart, and the counter is a per-process atomic. Files are opened `O_EXCL`, so a name that already exists fails that allocation rather than sharing the file.
- **POSIX only today.** The fallback path uses `open` / `ftruncate` / `mmap MAP_SHARED` / `munmap` / `unlink`. Windows pools currently take only the anonymous `VirtualAlloc` path.
- **Distinct from block offloading.** Block offloading (see [Block Offloading](offloading.md)) streams pre-existing parted-table data through queries one segment at a time. The file-backed pool fallback handles fresh anonymous allocations that exceed RAM. Both let workloads exceed RAM, but at different layers and for different shapes of work.

## Slab Cache

For the most common allocation sizes, a slab cache provides O(1) allocation and deallocation by maintaining per-order stacks of pre-split blocks.

```c
#define RAY_SLAB_CACHE_SIZE  64   /* max blocks cached per order   */
#define RAY_SLAB_ORDERS      11   /* orders 6..16 (64B to 64KB)    */
```

The slab cache covers orders 6 through 16 (64 bytes to 64 KB), which account for the vast majority of allocations: scalar atoms, short vectors, list nodes, string pool chunks, and morsel-sized buffers. When a slab is empty, it refills from the buddy allocator. When full, freed blocks fall through to buddy deallocation.

## Thread-Local Heaps

Each thread has its own heap, identified by a `heap_id` (u16). Heap IDs are allocated from an atomic bitmap, ensuring no two threads share a heap.

### Why Per-Thread Heaps?

The buddy allocator's free lists are not thread-safe by design. Rather than adding locks (which would destroy performance for the most common allocation path), each thread operates on its own set of free lists. This eliminates all contention on the fast path.

### Cross-Heap Free

When thread A allocates a block and thread B needs to free it (common in parallel query execution), the free is deferred:

1. Thread B pushes the block onto a **lock-free LIFO** (compare-and-swap linked list) associated with thread A's heap
2. Thread A periodically calls `ray_heap_flush_foreign()` to drain this LIFO and coalesce the blocks into its own free lists

The handoff API:

```c
ray_heap_push_pending(block);    /* enqueue to owning heap's LIFO   */
ray_heap_drain_pending();         /* drain LIFO into local free lists */
ray_heap_flush_foreign();        /* reclaim all foreign-freed blocks */
```

This design means the common case (thread-local alloc/free) is completely lock-free, and the uncommon case (cross-thread free) uses a single atomic CAS per block.

## Arena Allocator

For bulk short-lived allocations (e.g., the symbol intern table, temporary parse trees), Rayforce provides an arena (bump) allocator.

```c
/* Create an arena */
ray_arena_t arena;
ray_arena_init(&arena);

/* Allocate from the arena (bump pointer, no individual free) */
void* ptr = ray_arena_alloc(&arena, size);

/* Reset (reuse memory without returning to OS) */
ray_arena_reset(&arena);

/* Destroy (return all memory) */
ray_arena_destroy(&arena);
```

Blocks allocated from an arena carry the `RAY_ATTR_ARENA` flag in their `attrs` field. This flag makes `ray_retain` and `ray_release` no-ops, since arena blocks are freed all at once when the arena is destroyed. This eliminates reference counting overhead for temporary objects.

### Use Cases

- **Symbol intern table** — String atoms are arena-allocated since they live for the duration of the process
- **Parse trees** — Rayfall parser allocates AST nodes from a per-parse arena, freed after compilation
- **Temporary buffers** — Intermediate hash tables, sort buffers, and other transient structures

## COW Ref Counting

Rayforce uses **copy-on-write (COW)** semantics to allow safe sharing of data between multiple consumers without copying.

### API

| Function | Behavior |
|---|---|
| `ray_retain(v)` | Increment reference count. No-op if `RAY_ATTR_ARENA` is set, or if `v` is a `RAY_ERROR` object. |
| `ray_release(v)` | Decrement reference count. If it reaches zero, free the block (and recursively release children for lists/tables). No-op for arena blocks, and for `RAY_ERROR` objects (see caveat below). |
| `ray_cow(v)` | If `rc > 1`, allocate a new block and copy the data, returning the new block (caller owns it). If `rc == 1`, return the same block (caller already has exclusive ownership). Returns `v` unchanged if it is a `RAY_ERROR` object. |

!!! warning "`ray_release` is a no-op on error objects"
    `ray_retain`, `ray_release`, and `ray_cow` all early-return when handed a `RAY_ERROR` object (`RAY_IS_ERR(v)` is true). This means `ray_release` will **not** reclaim an error — a caller that holds the sole reference and wants the block freed must call `ray_error_free(err)` instead. Releasing an error is silently ignored, so the block leaks until heap teardown. An error's message lives in the error's own block (`ray_err_msg`), so `ray_error_free` frees both, and an error made on a worker thread may be freed on another.

### COW Cleanup Pattern

After `ray_cow` returns a new copy, all error paths must release it to prevent leaks. The standard pattern uses `goto fail`:

```c
ray_t* original = vec;
vec = ray_cow(vec);
if (RAY_IS_ERR(vec)) return vec;

/* ... mutate vec ... */
if (error_condition) goto fail;

return vec;

fail:
    if (vec != original) ray_release(vec);
    return RAY_ERR_PTR(err);
```

### How COW Enables Zero-Copy Operations

- **Slices** — `ray_vec_slice` creates a view (`enc = RAY_VENC_VIEW`): a new header pointing into the parent's data, incrementing the parent's refcount. No data is copied. Two encodings differ: a Stored vector's slice is a view of its pinned decode, and a Bits vector's slice is a Bits copy of the window (a word shift per 64 rows), so it keeps being read in place.
- **Decoding encodings** — `ray_cow` on a Stored or Bits vector always gives a plain copy, whatever its reference count: its `ray_data()` is a shared decode, never writable.
- **Table projections** — Selecting a subset of columns creates new table headers that share the underlying column vectors via retain.
- **CSR sharing** — Multiple graph queries can share the same CSR vectors. Mutations (e.g., adding edges) trigger COW only on the modified vector.
- **DAG intermediates** — When a DAG node's output feeds multiple consumers, the vector is shared via retain rather than copied.

## Allocation API Summary

| Function | Purpose | Thread Safety |
|---|---|---|
| `ray_alloc(size)` | General allocation (buddy + slab) | Thread-local (no locks) |
| `ray_free(v)` | General deallocation (may defer cross-heap) | Lock-free CAS for cross-heap |
| `ray_retain(v)` | Increment ref count | Plain inc; atomic only when the thread-local `ray_rc_sync` flag is set |
| `ray_release(v)` | Decrement ref count, free at zero | Plain dec + free; atomic only when `ray_rc_sync` is set |
| `ray_cow(v)` | Copy-on-write (copy if shared) | Plain rc read; atomic load only when `ray_rc_sync` is set |
| `ray_arena_alloc(a, size)` | Bump allocation from arena | Not thread-safe (per-arena) |
| `ray_arena_reset(a)` | Reset arena (reuse memory) | Not thread-safe |
| `ray_arena_destroy(a)` | Free all arena memory | Not thread-safe |
| `ray_sys_alloc(size)` | System allocator (mmap/VirtualAlloc) | Thread-safe (OS-level) |
| `ray_sys_free(ptr, size)` | System deallocator (munmap/VirtualFree) | Thread-safe (OS-level) |

!!! note "Refcount atomicity is conditional"
    `ray_retain`/`ray_release`/`ray_cow` use plain non-atomic increments/decrements on the fast path. They upgrade to atomic operations only when the thread-local `ray_rc_sync` flag is set, which the pool sets while dispatching work across worker threads (parallel query execution). Single-threaded evaluation never pays the atomic cost.

## Memory Layout Visualization

A complete picture of how a vector looks in memory:

```text
/* ray_t* vec = ray_vec_new(RAY_I64, 4); with values [10, 20, 30, 40] */

Offset  Field          Value
------  -----          -----
 0      b16[16]        all zero (statistics slot, unused)
16      op_a / op_b    0 / 0 (not a slice)
32      ctx            NULL
40      side           NULL (no index)
48      type           5 (RAY_I64)
49      attrs          0
50      enc            0 (plain)
51      order / mmod   7 (block = 128 bytes = 64 header + 32 data) / 0 (heap)
52      rc             1 (one reference)
56      len            4 (4 elements)
64      data[0]        10 (int64_t)
72      data[1]        20
80      data[2]        30
88      data[3]        40
```

There is no null bitmap: a null element holds its type's null sentinel, and `RAY_ATTR_HAS_NULLS` in `attrs` marks that the vector may contain one.
