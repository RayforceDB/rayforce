# Core C API Reference

!!! note "Headers and include paths"
    Include `<rayforce.h>` for the bulk of the public API. A few internal helpers documented here live in their own headers — in particular `ray_cow` and the `ray_heap_init` / `ray_heap_destroy` lifecycle calls are declared in `"mem/heap.h"`, not in `<rayforce.h>`. Some names this page mentions only to describe engine behaviour are internal declarations, not public API: the journal's `ray_journal_replay` and its `RAY_JREPLAY_*` statuses (`src/store/journal.h`), and the construction and registration of native functions: `ray_fn_unary`, `ray_fn_binary`, `ray_fn_vary`, `ray_env_bind` and `ray_env_bind_flat` (`src/lang/env.h`). `<rayforce.h>` defines the function type codes `RAY_UNARY`, `RAY_BINARY` and `RAY_VARY`, but declares none of these calls; its binding call is `ray_env_set`. The Makefile builds the static archive `librayforce.a` (`make lib`) and, for hosts that load the engine at run time, the shared library `librayforce.so` / `librayforce.dylib` (`make shared`); the release archives carry the shared library next to `rayforce.h`. Neither promises an ABI across revisions: use the header of the commit the library was built from. On Linux, link the archive with `-Wl,--gc-sections -lm -lpthread` so the linker can discard unused function and data sections.

    Building against a source checkout uses two include roots, `cc -Iinclude -Isrc ...`. Building against a staged install (`make install-headers`) uses the staged pair instead: `cc -Iinstall/include -Iinstall/include/rayforce/src ...` - the quoted, `src/`-relative includes of `ops.h`, `parquet.h` and `heap.h` do not resolve from a flat directory. The target fails loudly on a failed copy, so a successful run leaves a complete staged tree. Staging is a convenience, not an SDK contract: it promises the header contents at the commit that staged them, no ABI stability and no API stability, so stage from the same engine revision you built the archive against.

## Floating-point environment for compressed columns

Generation-2 compressed F32/F64 I/O requires **default floating-point controls** on every calling/executing thread: round-to-nearest (`FE_TONEAREST`), masked FP exceptions, and gradual underflow (FTZ and DAZ disabled). Embedders must maintain those controls during calls. Rayforce does not silently change or normalize them; sticky exception status flags need not be clear and arithmetic may set them. Detected unsupported controls produce `fpenv` (`RAY_ERR_FPENV` in C), not a corruption error. Restore supported controls before retrying the same mapped column; an environment failure is transient, not permanently cached.

The refusal applies conservatively to compressed float writes and whole-column materialization, including decoded-cache hits and non-ALP encodings. ALP range decoding also checks the executing thread. It does not change the file format or require every non-ALP range read to reject nondefault controls.

Detection is deliberately limited: standard rounding is checked, plus SSE rounding, FTZ/DAZ and exception masks on supported x86 SSE builds. This is **not a complete portable FP-environment validator**: x87 trap masks are not checked, and on other native architectures only standard rounding is checked. WebAssembly has fixed nearest rounding. Maintaining other required controls remains the embedder's responsibility; passing a check is not proof that every control is supported.

Use `ray_table_col` / `ray_table_col_idx` to obtain an owned `RAY_ERROR` on a failed materialization (free it with `ray_error_free`). The older `ray_table_get_col` / `ray_table_get_col_idx` getters collapse decode errors to `NULL`. Successful plain columns returned by these getters are borrowed from the table: valid while the table lives and that column is not replaced (`ray_table_set_col_idx` releases the column it replaces); retain one to keep it longer. Enum-returning save APIs report `RAY_ERR_FPENV`; reconstructing it with `ray_error(ray_err_code_str(err), NULL)` supplies the default explanation.

## Ownership conventions

Every value is a reference-counted `ray_t`. `include/rayforce.h` states, next to each function, who releases what; where a function's comment says nothing, these rules hold:

- **Arguments are borrowed.** The function neither keeps nor releases the caller's reference. A function that stores the value (a list item, a table column, an environment binding) takes a reference of its own, so the caller still releases its own. An argument marked *consumes* is taken: the caller does not use or release it afterwards. The growing writes take theirs on success only, and leave it untouched on failure: `ray_vec_append`, `ray_vec_append_raw`, `ray_vec_reserve`, `ray_vec_set`, `ray_vec_insert_at`, `ray_str_vec_append`, `ray_str_vec_set`, `ray_str_vec_insert_at`, `ray_str_vec_compact`, `ray_list_append`, `ray_list_set` and `ray_list_insert_at`. Release their answer, not the input, and keep the input until the answer is checked.
- **Results are owned.** The caller holds one reference and ends it with `ray_release`. A result marked *borrowed* points into a value the caller already holds, or into process state. It is not released, and it is valid while what it points into lives and is not changed; `ray_retain` keeps it longer. Each such comment says what it points into.
- **Errors are owned and freed with `ray_error_free`.** `ray_release` is a no-op on an error. `RAY_OOM_OBJ`, the error made when there is no memory for one, needs no freeing, and `ray_error_free` ignores it. Given an error where they expect a value, the writes and the functions that answer an owned value built from their argument (`ray_vec_slice`, `ray_vec_concat`, the inserts, `ray_table_add_col`, `ray_dict_new`, `ray_dict_upsert`, `ray_dict_remove`) answer that same error, not a copy: free it once. The getters (`ray_vec_get`, `ray_list_get`, `ray_table_col`, `ray_table_get_col`, `ray_table_schema`, `ray_dict_keys`, `ray_dict_vals`, `ray_dict_get`) answer `NULL`. In every case the caller still frees its own error once. These calls treat it otherwise, as their comments describe.
    - `ray_table_validate_rectangular` answers a new error with the input's code, so both are freed;
    - `ray_fmt` formats the error like any value.
    - `ray_ser` serializes the error like any value.
    - the IPC sends send or refuse it like any value.
- **`const char*` results** point into the value they were read from, or into static or thread-local storage, as each comment says. They are never freed, and they are not NUL-terminated unless the comment says so.
- **`const char*` and byte arguments** are read during the call, or copied, unless the comment says they are kept (the progress API keeps its labels).

## Lifecycle

Every program must initialize the heap allocator and symbol table before using any other API. Destroy them in reverse order when done.

### ray_heap_init

Initializes the thread-local buddy allocator, slab cache, and memory subsystem. Must be called once per thread before any allocation. The main thread must call this before any other Rayforce function.

```c
void ray_heap_init(void);
```

### ray_heap_destroy

Tears down the thread-local heap, releasing all buddy blocks and slab caches back to the OS. Call once per thread at shutdown, after releasing all `ray_t` objects.

```c
void ray_heap_destroy(void);
```

### ray_sym_init

Initializes the global symbol intern table. Must be called after `ray_heap_init()` and before interning any symbols, loading CSV files, or creating tables with symbol columns. Returns `RAY_OK` on success.

```c
ray_err_t ray_sym_init(void);
```

### ray_sym_destroy

Frees the global symbol intern table and its arena-backed storage. Call at shutdown, before `ray_heap_destroy()`.

```c
void ray_sym_destroy(void);
```

#### Typical lifecycle pattern

```c
#include <rayforce.h>

int main(int argc, char** argv) {
    ray_runtime_t* runtime = ray_runtime_create(argc, argv);
    if (!runtime) return 1;

    /* ... use Rayforce API ... */

    ray_runtime_destroy(runtime);
    return 0;
}
```

#### One evaluating thread

One thread evaluates in a runtime at a time. Evaluating is `ray_eval_str`, `ray_select` and the like, and also whatever runs Rayfall code for a caller:

- `ray_poll_run` and `ray_poll_run_for`, which serve requests, hooks and timers;
- `ray_poll_destroy`, `ray_ipc_close`, and `ray_runtime_destroy` with a poll still attached, which run close hooks;
- `ray_ipc_connect` and a sync send (`ray_ipc_send`), which evaluate what the server sends meanwhile, and the close hook if the connection ends;
- sending a lazy value (sync or async) or serializing it with `ray_ser`, which evaluates it first.

The engine's own worker threads are its affair. Another thread may stop an evaluation with `ray_request_interrupt`.

A process may serve IPC on one thread while another waits on a sync send only because the waiting thread does not evaluate meanwhile. The server it waits for must therefore send it nothing but the reply, no `.ipc.on.close` hook may be set (it would run on the waiting thread if the connection ended), the value sent must be materialised, and the two threads must use different polls. An interrupt requested during the wait is the waiting send's, which forwards it to its server; a client's cancel of a served request stops only that request.

#### What ends with the runtime

What a runtime gave out is valid until `ray_runtime_destroy`. Release everything before calling it. Afterwards the following are invalid, whatever their reference counts and whichever thread made or holds them, a copy kept in static or thread-local storage included:

- every `ray_t*`, owned or borrowed: values, results of `ray_fmt`, error objects, tables mapped from disk, and what `ray_sym_str` and `ray_env_get` answer. No function may be given one, `ray_retain`, `ray_release`, `ray_free` and `ray_error_free` included;
- every pointer borrowed from one, by `ray_data`, `ray_data_slice_path`, `ray_vec_get`, `ray_str_ptr`, `ray_str_vec_get`, `ray_err_msg` or `ray_sym_vec_domain`;
- buffers of `ray_alloc_raw`, `ray_calloc_raw` and `ray_realloc_raw`, which may not be given to `ray_free_raw` or `ray_realloc_raw` either;
- the array of `ray_sym_strings_borrow`;
- symbol ids, unless the next runtime is created from this one's symbol table, saved with `ray_sym_save` (`ray_runtime_create_with_sym`): the saved ids are kept then.

A poll, and the connection handles that live in it, inbound or outbound, end earlier: detach it with `ray_runtime_set_poll(NULL)` and destroy it with `ray_poll_destroy` before destroying the runtime. A poll still attached when `ray_runtime_destroy` is called is emptied by that call: its connections and listeners are closed, which runs the close hooks, and its timers and multicast subscriptions are dropped. `ray_poll_destroy` may then follow. In both calls, a connection that a close hook opens meanwhile is closed too, without a close hook of its own. While either call runs, a synchronous send (`ray_ipc_send`) without a time limit, on any connection of that poll, answers an `io` error, `connection closing`, with nothing written, so that a peer that never answers cannot hold the teardown up; one with a limit still waits up to it. A poll detached but not destroyed is not known to the runtime: destroy it before.

Still valid afterwards are the static `RAY_NULL_OBJ` and `RAY_OOM_OBJ`, the static texts of `ray_err_code`, `ray_err_code_str`, `ray_error_usage`, `ray_version_string` and `ray_git_commit`, and `ray_error_msg` under its own rule (until the next error on the thread, or `ray_error_clear`). A callback given to `ray_progress_set_callback` stays registered, in the next runtime too, until it is replaced: keep its `user` valid as long. Append-only logs (`ray_aof_*`) do not depend on a runtime.

#### Processes and `fork()`

A child that an embedding process `fork()`s and that runs Rayforce code must `exec` a fresh program, which then calls `ray_runtime_create` itself.  Calling `ray_runtime_create` in the forked copy does not give it an allocator of its own: the copy keeps the parent's heaps.  Memory that has spilled to files is not inherited by a forked child at all, so a forked copy that reaches it faults.  See [the memory guide on spilling](../guides/memory.md#8-total-ram-and-out-of-core-spill).

## Memory Management

Rayforce uses its own buddy allocator with slab cache. Never use `malloc`/`free` for `ray_t` objects. All objects use COW (copy-on-write) ref counting for safe sharing.

### ray_alloc

Allocates a `ray_t` block with at least `data_size` bytes of data space (beyond the 32-byte header). Uses the slab cache for common sizes, buddy allocator for larger blocks. The returned block has `rc = 1`. Returns `NULL` on OOM.

```c
ray_t* ray_alloc(size_t data_size);
```

### ray_free

Returns a `ray_t` block, and what it owns, to the allocator, whatever its reference count: call it only on a block whose one reference you hold, and use `ray_release()` otherwise. `NULL`, errors (free them with `ray_error_free`) and arena or static values are ignored. Supports cross-thread free: blocks freed from a non-owning thread are enqueued to a lock-free LIFO and reclaimed when the owning heap flushes foreign blocks.

```c
void ray_free(ray_t* v);
```

### ray_retain

Increments the reference count of a `ray_t` object. Call when storing an additional reference to an object (e.g., adding a column to a table while keeping the original pointer).

```c
void ray_retain(ray_t* v);
```

### ray_release

Decrements the reference count. When `rc` reaches zero, the object and any owned children are freed. This is the primary way to dispose of `ray_t` objects. Safe to call on `NULL`. Errors (free them with `ray_error_free`) and arena or static values (`RAY_NULL_OBJ`, the symbol table's strings) are ignored, as they are by `ray_retain`.

```c
void ray_release(ray_t* v);
```

### ray_shallow_bytes / ray_retained_bytes

How many bytes of native memory a value stands for, so an embedding runtime (an OCaml or Python binding that wraps a `ray_t*` in a finalized object) can charge its garbage collector for the wrapper. Neither call allocates on the Rayforce heap.

```c
size_t ray_shallow_bytes(const ray_t* v);
size_t ray_retained_bytes(const ray_t* v);
```

`ray_shallow_bytes` is what this value's own release gives back: the block the allocator committed for it (header plus capacity; a buddy block is a power of two, a large direct block its exact page-rounded mapping) plus the private storage that no public API hands out on its own and that only this value releases:

- a long string atom's payload and a GUID atom's payload;
- a string vector's pool;
- an attached accelerator index with its tables;
- a file-mapped column's mapping (a splayed string column's region is charged to the column; the pool block inside it reports 0).

Values that are reachable but are values in their own right are **not** included: list elements, table and dict slots, lambda parts, a slice's parent. A table and its separately wrapped columns are therefore never charged twice; a slice reports only its header block. Non-owning values report 0: the null and OOM singletons, arena-allocated values, borrowed blocks, an index that is a passenger in a column's mapping. A string pool shared by copy-on-write copies of one vector is charged to each copy. Symbol domains, lazy DAGs and opaque native handles (HNSW, graph) are outside the accounting.

`ray_retained_bytes` is the shallow figure of the value plus that of everything reachable through ownership edges (list elements, table and dict slots, lambda parts, slice parents, parted segments), each distinct block counted once. Sharing inside the walked graph is not double counted, but two calls on two values that share children both report the shared part. Use it for diagnostics; drive GC pressure with the shallow figure.

```c
ray_t* col = ray_vec_new(RAY_I64, 1000000);
/* ... */
caml_alloc_custom_mem(&ops, sizeof(ray_t*), ray_shallow_bytes(col));  /* OCaml: charge the GC */
```

### ray_heap_set_anon_watermark / ray_heap_anon_watermark / ray_heap_anon_peak

The spill threshold the engine's `-m SIZE` sets, for a program that embeds the library. The heap counts the anonymous memory it maps itself: pools, direct blocks and sys blocks. A new pool, direct block or large sys block that would push the count past the anon watermark is backed by a spill file (under `RAY_HEAP_SWAP`, else `TMPDIR`) instead; where no spill file can be made it stays in anonymous RAM rather than fail. It is a threshold the engine manages, not a cap on the process's RAM nor a guarantee against the OOM killer: mapped inputs and the page cache, and what the host allocates itself, are outside the count (see [Memory](../guides/memory.md)). The default is `ray_sys_ram_limit()` — physical RAM, or a smaller container/cgroup limit — less a quarter of it, at least 3 GiB and at most half, left to the page cache.

```c
void    ray_heap_set_anon_watermark(int64_t bytes);  /* 0 restores the default */
int64_t ray_heap_anon_watermark(void);               /* the threshold in force */
int64_t ray_heap_anon_peak(void);                    /* peak of the heap's anonymous mappings */
```

`ray_heap_anon_watermark` resolves 0 to the default. `ray_heap_anon_peak` is the high-water mark, since process start, of the anonymous mappings the heap tracks, counted at their mapped size, spill excluded. It is not the process's RSS, nor all the RAM the embedding process uses. They are what `.sys.mem` reports as `anon-watermark` and `anon-peak`.

On Linux the heap also locks the anonymous memory it maps under the watermark against swap-out, a page at a time as it is faulted in (`MLOCK_ONFAULT`), and best effort. The smaller of the watermark and half the RAM limit is the budget for new locks: a mapping that would take the locked bytes past it is left unlocked. Setting the watermark lower unlocks nothing at once: pools and cached blocks are unlocked later, as the heap trims them, and live large blocks stay locked until they are freed, so the locked bytes can stay above the new bound for a while. An embedding keeps its host's `RLIMIT_MEMLOCK`, and what does not fit stays unlocked (see [Memory](../guides/memory.md#8-total-ram-and-out-of-core-spill)); `RAY_HEAP_MLOCK=0` turns locking off.

```c
ray_heap_set_anon_watermark(INT64_C(6) << 30);   /* as -m 6G */
```

### ray_query_time_set_limit / ray_query_time_limit

The per-request time limit the engine's `--query-time MS` sets, for a program that embeds the library and serves requests with `ray_poll_run`. It is the longest one request may evaluate, in milliseconds; 0, the default, is no limit, and a negative value is 0.

```c
void    ray_query_time_set_limit(int64_t ms);   /* 0: no limit */
int64_t ray_query_time_limit(void);             /* the limit in force */
```

- **What is limited:** a REPL line, or an IPC message, sync or async, a string or an expression. The startup script, timers, `ray_eval_str` and requests written to the journal are not limited (a journaled request is run to its end on replay, as with `--query-mem`).
- **What is measured:** the monotonic time from when the request starts evaluating, not from when it arrived. Time spent queued behind other requests is not counted; a client that wants an end-to-end bound has `.ipc.send`'s timeout.
- **How it stops:** at the next cancel checkpoint past the deadline, on the pool's workers too, as a cancel stops it. A sync send the request is waiting in forwards a cancel to its server, as for a client's cancel, and waits for that server's answer. The request answers a `limit` error, `query time N ms exceeds --query-time M ms`, where N is how long it had run when it was stopped. A client's own cancel still answers `cancel`.
- **Not a rollback:** what the request had bound stays bound. A request that passed its deadline but met no checkpoint after it runs to its end, keeps its writes and still answers `limit`. Check for those writes before retrying.
- **Nested requests:** a request served while another waits in a sync send gets a fresh budget. The outer request's deadline keeps running meanwhile and is restored when the inner one returns; if it passed meanwhile, the outer request stops at its first checkpoint back.
- **When it applies:** the limit belongs to the process. Set it from the evaluating thread (for example before `ray_poll_run`, or from a native function running on that thread) at any time; it applies from the next request. The calls that construct and register native functions are internal; see the note on headers at the top of this page.
- **Cost:** with no limit, deadline checks read no clock. A limited request reads the clock when it starts and checks its deadline once more when it ends, unless a checkpoint already found it late or the request returned `cancel` in response to its own cancellation. Interpreter checkpoints (a compiled call, a loop's jump back) read it every 64th time, and row-block and worker checkpoints read it each time. On a loop of 3 million interpreted calls, nearly all checkpoints, this measured up to about 4% slower than with no limit; parallel row work measured the same ([#2505](https://github.com/RayforceDB/rayforce/issues/2505)).

```c
ray_query_time_set_limit(2000);   /* as --query-time 2000 */
ray_poll_run(poll);
```

### ray_ipc_hangup_cancel_set / ray_ipc_hangup_cancel

Whether a sync request served by `ray_poll_run` stops when its client hangs up, as Rayfall's [`.ipc.hangup`](../namespaces/ipc.md#ipc-hangup) sets it. **Off by default**, and back to off in a new runtime, so an embedding that does not call it serves exactly as before.

```c
void ray_ipc_hangup_cancel_set(bool on);
bool ray_ipc_hangup_cancel(void);         /* the setting in force */
```

- **What stops:** with it on, a sync request whose client closed, reset or **half-closed** its connection stops at its next cancel checkpoint and answers `cancel`, `the client of this request hung up`; the query log records `cancel`. A sync send it waits in forwards a cancel to its server.
- **Half-close:** a client that shuts down its sending side and still waits to read the answer is taken as gone, and gets the cancel. Leave the setting off for such clients.
- **Never stopped by it:** async requests, REPL lines, the startup script, timers, `ray_eval_str` and journaled requests.
- **Who looks:** only the thread evaluating the request, at its checkpoints, at most every 10 ms, with a peek that consumes nothing; never a pool worker. A request served while another waits in a sync send is watched for its own client, and the outer request's watch comes back after it.
- **Off:** a request whose client hung up runs to its end or to `--query-time`. `.time.sleep` in a sync request ends on its client's hang-up in both settings, as it always has.
- **When it applies:** the setting belongs to the process; set it from the evaluating thread, for example before `ray_poll_run`. It applies from the next request.

```c
ray_ipc_hangup_cancel_set(true);   /* as (.ipc.hangup 1) */
ray_poll_run(poll);
```

### ray_cow

For a valid non-arena heap value, reuses a sole-owner header (`rc == 1`); otherwise copies its allocation and returns a header with `rc = 1`. A successful copy consumes one input reference; other owners retain the original. If allocation fails, the input reference remains owned by the caller. Arena headers retain their existing special lifetime policy.

This is not a recursive deep copy. In particular, copying a slice header retains its backing parent rather than materializing independent writable data. Header uniqueness alone does not authorize mutation through a backing pointer.

```c
ray_t* ray_cow(ray_t* v);
```

#### COW ownership pattern

```c
/* v is an owned, valid non-arena, non-slice vector. */
ray_t* alias = ray_retain(v);
ray_t* writable = ray_cow(v);
if (!writable || RAY_IS_ERR(writable)) {
    if (writable && RAY_IS_ERR(writable)) ray_error_free(writable);
    ray_release(v);       /* failed COW did not consume this reference */
    ray_release(alias);
    return;
}
/* COW consumed v's input reference; alias still owns the old value. */
/* Use the appropriate mutator for writable, then release each owner once. */
ray_release(writable);
ray_release(alias);
```

## Atom Constructors

Atoms are scalar values stored in the `ray_t` header (no trailing data). Each constructor returns a heap-allocated `ray_t*` with `rc = 1` and a negative `type` field indicating an atom.

### ray_bool

Creates a boolean atom. The value is stored in the `b8` field of the header.

```c
ray_t* ray_bool(bool val);
```

### ray_u8

Creates an unsigned 8-bit integer atom.

```c
ray_t* ray_u8(uint8_t val);
```

### ray_i16

Creates a signed 16-bit integer atom.

```c
ray_t* ray_i16(int16_t val);
```

### ray_i32

Creates a signed 32-bit integer atom.

```c
ray_t* ray_i32(int32_t val);
```

### ray_i64

Creates a signed 64-bit integer atom. Also used for symbol IDs, dates, times, and timestamps internally.

```c
ray_t* ray_i64(int64_t val);
```

### ray_f64

Creates a 64-bit floating-point atom.

```c
ray_t* ray_f64(double val);
```

### ray_str

Creates a string atom. Strings of 7 bytes or fewer are stored inline (SSO in the header). Longer strings allocate a child block. The string is copied; the caller retains ownership of `s`.

```c
ray_t* ray_str(const char* s, size_t len);
```

### ray_sym

Creates a symbol atom from an intern table ID. Use `ray_sym_intern()` to get the ID first. The symbol references the global intern table; the atom itself stores only the integer ID.

```c
ray_t* ray_sym(int64_t id);

/* Usage: */
int64_t id = ray_sym_intern("hello", 5);
ray_t* s = ray_sym(id);
```

### ray_date

Creates a date atom. The value is an integer representing days since epoch (2000-01-01).

```c
ray_t* ray_date(int64_t val);
```

### ray_time

Creates a time atom. The value is milliseconds since midnight.

```c
ray_t* ray_time(int64_t val);
```

### ray_timestamp

Creates a timestamp atom. The value is nanoseconds since epoch.

```c
ray_t* ray_timestamp(int64_t val);
```

### ray_guid

Creates a 128-bit GUID atom from a 16-byte array.

```c
ray_t* ray_guid(const uint8_t* bytes);
```

## Vector API

Vectors are the fundamental columnar container. Each vector has a typed element array following the 32-byte header. All vector operations process data in 1024-element morsels.

### ray_vec_new

Creates an empty vector with the given element type and initial capacity. The vector length is 0; capacity determines pre-allocated space to avoid reallocation during appends.

```c
ray_t* ray_vec_new(int8_t type, int64_t capacity);

/* Create a 64-bit integer vector with room for 1000 elements */
ray_t* v = ray_vec_new(RAY_I64, 1000);
```

### ray_vec_append

Appends a single element to the end of the vector, copied from `elem`, which must point to a value of the correct type and size. A growing write: on success it takes the caller's vector and answers it, its copy when it was shared, or a grown block when it was full. On a failure it answers an owned error and leaves the vector untouched and still the caller's (#1857). Keep the input until the answer is checked, or use `ray_vec_append_take`, which releases the input on a failure.

```c
ray_t* ray_vec_append(ray_t* vec, const void* elem);

int64_t val = 42;
ray_t* nv = ray_vec_append(v, &val);
if (RAY_IS_ERR(nv)) { ray_release(v); return nv; }
v = nv;   /* on success the answer replaces the input */
```

For a supported non-STR slice, append, raw append and single-element insertion construct an independent result from the visible range. The parent, other views and their indexes/attributes remain unchanged; SYM width and domain are preserved. The source pointer may refer into the old backing allocation: the slice keeps that allocation alive until all copies finish.

```c
ray_t* ray_vec_append_raw(ray_t* vec, const void* src, int64_t count);
ray_t* ray_vec_insert_at(ray_t* vec, int64_t idx, const void* elem);
```

These are growing writes too: a successful operation, on a slice or a whole vector, consumes one input reference, and on a failure the caller still owns the original input. Keep its pointer until success, and free a returned owned error with `ray_error_free`. Raw append of zero elements remains an identity/no-op and permits a NULL source. `ray_vec_append_raw` copies the cells verbatim, and a null sentinel among them (`0Nl` for I64, NaN for F64 and so on) is a null from then on: the vector's null flag is raised when one is copied in, as `ray_vec_from_raw` does, so the caller need not raise it. The scan this needs costs about 1.4 instructions per 8-byte cell.

### ray_vec_reserve

Makes room in the payload block for `additional` more cells past the length of a fixed-width vector, so that appends totalling that many cells (`ray_vec_append`, `ray_vec_append_raw`) write into that block and do not regrow the cells. That is the whole promise: what else an append allocates, such as extending an attached hash index over the new rows, it still allocates. `ray_vec_new(type, capacity)` sets the capacity only at creation; this sets it later, for a caller that appends a count it knows in batches (a stream decoded in chunks, a binding's iterator with a size hint) and would otherwise pay a regrowth, and hold the old and the new block, at each doubling.

```c
ray_t* ray_vec_reserve(ray_t* vec, int64_t additional);

/* Appends n cells from src to v in batches of 256 after one reserve.
 * Takes v on every answer: an owned vector, or an owned error that the
 * caller frees with ray_error_free. */
static ray_t* append_batches(ray_t* v, const int64_t* src, int64_t n) {
    ray_t* nv = ray_vec_reserve(v, n);
    if (RAY_IS_ERR(nv)) { ray_release(v); return nv; }   /* failure: v is still ours */
    v = nv;                                              /* success: v was taken, use the answer */
    for (int64_t i = 0; i < n; i += 256) {
        int64_t k = n - i < 256 ? n - i : 256;
        nv = ray_vec_append_raw(v, src + i, k);          /* the cells do not regrow */
        if (RAY_IS_ERR(nv)) { ray_release(v); return nv; }   /* still checked, as any append */
        v = nv;
    }
    return v;
}
```

Every answer replaces the input, including the answer to the reserve. Do not keep the pointer you passed in after a successful call: the answer may be a different block. Do not write `v = ray_vec_append_raw(v, ...)` without the check either. On a failure that loses `v`, which is still the caller's. For that form, use `ray_vec_append_raw_take`.

What the reserve does to the input, by kind of vector:

- **Held alone:** the answer is the same vector, or a grown block. The pointer may change.
- **Shared** (another holder has a reference, `rc > 1`): the answer is a copy. Your reference to the input is taken, and the other holders keep the original, unchanged. This also happens when `additional` is 0. A reserve is never a way to grow a vector for another holder.
- **Slice** (`ray_vec_slice`): the answer is a new heap vector that holds only the visible cells. The parent and other views are unchanged. The answer keeps the slice's null flag (the parent's flag counts as well), its symbol width and domain, and the slice's own sorted flag. A slice carries no index.
- **Sorted:** the sorted flag is internal, with no public setter or test. The reserve keeps it, but the first append after it clears it, as any append does. A slice made by `ray_vec_slice` does not inherit its parent's sorted flag, so reserving that slice gives a vector without it.
- **File-mapped:** the answer is a heap copy.

Only the cells are guaranteed space. Appends totalling `additional` cells, through `ray_vec_append` or `ray_vec_append_raw`, write into the answer's payload block without reallocating it. Nothing else is guaranteed:

- the reserve can give more room than asked, never less;
- a hash index attached to the vector still allocates as appends extend it, and any other index is dropped by the first append;
- a later write that copies (because the vector became shared again, or because it is a slice) allocates as usual;
- `ray_vec_set`, `ray_vec_insert_at` and the `STR` writes are outside the promise.

A growing write, with the contract of `ray_vec_append_raw`: on success it takes the caller's vector and answers it, its copy when it was shared, a vector of its own when it was a slice, or a grown block. On a failure it answers an owned error and the vector is untouched and still the caller's. Only the capacity changes: the length, the cells, an attached index and the attributes (the null flag, the sorted flag, a symbol vector's width and domain) stay. The answer is the caller's own, unshared, vector also when `additional` is 0. Growth follows the append rule, so it may reserve more than asked and a reserve before each batch stays amortized. A file-mapped vector is copied to the heap (held alone, the mapping is released; shared, the other holders keep it). An index that rides a column file's mapping, on the mapped vector or borrowed by a heap copy of it, is never carried over by reference and never dropped: the answer gets its own copy, of whatever kind it is (hash, sort, bloom, zone, chunk zone, part), also when `additional` is 0. That copy is an allocation, and when it fails the reserve answers `oom` with the input untouched and still indexed.

Errors: `type` for a non-vector or a `STR` vector (its slots are fixed-width but its strings are not; appends go through `ray_str_vec_append`), `range` for a negative `additional`, `oom` when the size does not fit or the memory is not there.

### ray_vec_set

Sets the element at index `idx`, copied from `elem`. The index must be in range `[0, len)`. A growing write: on success it takes the caller's vector and answers it or its copy, so release the answer and not the input. If the vector is shared (`rc > 1`), a copy is made first. On a failure (a wrong type, an index out of range, no memory) it answers an owned error, and the vector is untouched and still the caller's.

```c
ray_t* ray_vec_set(ray_t* vec, int64_t idx, const void* elem);
```

For a supported non-STR slice, this copies only the visible range into an independent vector, even if the slice header is unique. The parent and other views remain unchanged. Successful mutation consumes one input reference; if detachment allocation fails, the original input reference remains owned by the caller. Keep the original pointer until a successful return.

### ray_vec_get

Returns a pointer to the element at index `idx`, borrowed from the vector's payload: valid until the vector is written, grown or released. Returns `NULL` if `idx` is out of range, and for a RAY_STR vector (use `ray_str_vec_get`).

```c
void* ray_vec_get(ray_t* vec, int64_t idx);

int64_t* p = (int64_t*)ray_vec_get(v, 0);
if (p) printf("%lld\n", *p);
```

### ray_vec_slice

Creates a zero-copy slice referencing the original vector's data from `offset` to `offset + len`. The slice retains the parent (incrementing its `rc`); the caller may release its own parent reference while the slice exists. Mutations require COW. A direct `ray_cow` copies a slice header, not its backing payload; use the supported slice-aware `ray_vec_set`, `ray_vec_append`, `ray_vec_append_raw` or `ray_vec_insert_at` operations rather than treating that header copy as independent writable data.

```c
ray_t* ray_vec_slice(ray_t* vec, int64_t offset, int64_t len);

/* Zero-copy view of elements [10..20) */
ray_t* s = ray_vec_slice(v, 10, 10);
```

### ray_vec_concat

Creates a new vector containing all elements of `a` followed by all elements of `b`. Both vectors must have the same type. Returns a new vector with `rc = 1`.

```c
ray_t* ray_vec_concat(ray_t* a, ray_t* b);
```

### ray_vec_from_raw

Creates a vector by copying `count` elements from a raw C array. The data is copied; the caller retains ownership of the source array.

```c
ray_t* ray_vec_from_raw(int8_t type, const void* data, int64_t count);

int64_t vals[] = {10, 20, 30};
ray_t* v = ray_vec_from_raw(RAY_I64, vals, 3);
```

#### Null operations

```c
/* Set element at index 5 as null */
ray_vec_set_null(vec, 5, true);

/* Check if element is null */
if (ray_vec_is_null(vec, 5)) { /* ... */ }

/* Checked version returns RAY_ERR_RANGE on out-of-bounds */
ray_err_t err = ray_vec_set_null_checked(vec, idx, true);
```

The setters write the vector in place, without a copy: the caller holds its only reference. A slice is refused. `ray_vec_set_null_checked` answers `RAY_ERR_TYPE` for one, and `ray_vec_set_null` does nothing.

For a **shared vector or a slice**, use a copy-on-write setter. Pass the
address of a cell of the correct width to `ray_vec_set(v, i, &cell)`.
For STR, use `ray_str_vec_set(v, i, "", 0)` instead. The empty string is
the STR null. Calling `ray_vec_set` on STR returns a `type` error.

| Vector type | C cell | Null value |
|---|---|---|
| I16 | `int16_t` | `NULL_I16` |
| I32, DATE, TIME | `int32_t` | `NULL_I32` |
| I64, TIMESTAMP, TIMESPAN | `int64_t` | `NULL_I64` |
| F32 | `float` | `NULL_F32` |
| F64 | `double` | `NULL_F64` |
| GUID | `uint8_t[16]` | All zero bytes |
| SYM | Match the vector's index width (8, 16, 32 or 64 bits) | Symbol ID 0 |
| STR | `const char*` and `size_t` length | `""`, length 0 |

BOOL and U8 vectors have no null. The checked null setter returns
`RAY_ERR_TYPE` for them, and writing zero stores an ordinary zero.

Use a setter to keep null metadata current. A store through `ray_data`
can leave a null undetected. **Before casting**, test the source with
`ray_vec_is_null(v, i)` for a vector cell or `RAY_ATOM_IS_NULL(x)` for an
atom. A BOOL conversion cannot tell you whether the source was null.

Both copying setters follow the growing write rules. On success, replace
the input with the returned vector and release it once when finished.
On error, free the error with `ray_error_free`. You still own the unchanged
input. This example retries a failed write on a shared I64 vector and
writes a null into a slice of a STR vector.

```c
#include <rayforce.h>
#include <stdlib.h>
#include <string.h>

static void check(int ok) {
    if (!ok) abort();
}

int main(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    check(rt != NULL);
    int64_t values[] = {10, 20};
    int64_t missing = NULL_I64;
    ray_t* original = ray_vec_from_raw(RAY_I64, values, 2);
    check(!RAY_IS_ERR(original));
    ray_t* v = original;
    ray_retain(v);

    ray_t* next = ray_vec_set(v, 2, &missing);
    check(RAY_IS_ERR(next) && strcmp(ray_err_code(next), "range") == 0);
    ray_error_free(next);
    check(*(int64_t*)ray_vec_get(v, 1) == 20);

    next = ray_vec_set(v, 1, &missing);
    check(!RAY_IS_ERR(next));
    v = next;
    check(ray_vec_is_null(v, 1));
    check(*(int64_t*)ray_vec_get(original, 1) == 20);
    ray_release(v);
    ray_release(original);

    ray_t* parent = ray_vec_new(RAY_STR, 2);
    check(!RAY_IS_ERR(parent));
    parent = ray_str_vec_append_take(parent, "a", 1);
    check(!RAY_IS_ERR(parent));
    parent = ray_str_vec_append_take(parent, "b", 1);
    check(!RAY_IS_ERR(parent));
    ray_t* slice = ray_vec_slice(parent, 1, 1);
    check(!RAY_IS_ERR(slice));
    next = ray_str_vec_set(slice, 0, "", 0);
    check(!RAY_IS_ERR(next));
    slice = next;
    check(ray_vec_is_null(slice, 0));
    size_t len;
    const char* str = ray_str_vec_get(parent, 1, &len);
    check(len == 1 && str[0] == 'b');
    ray_release(slice);
    ray_release(parent);
    ray_runtime_destroy(rt);
    return 0;
}
```

## String Vector API

RAY_STR vectors have a specialized API because elements are variable-length. These functions handle the SSO/pool layout transparently.

### ray_str_vec_append

Appends a string to a RAY_STR vector. Strings of 12 bytes or fewer are stored inline; longer strings are written to the per-vector pool. The bytes are copied. A growing write: on success it takes the vector and answers it or its grown copy; on failure it answers an owned error and leaves the vector the caller's. Keep the input until the answer is checked, or use `ray_str_vec_append_take`, which releases the input on a failure.

```c
ray_t* ray_str_vec_append(ray_t* vec, const char* s, size_t len);

ray_t* v = ray_vec_new(RAY_STR, 100);
v = ray_str_vec_append_take(v, "hello", 5);
if (RAY_IS_ERR(v)) return v;
v = ray_str_vec_append_take(v, "a longer string here", 20);
if (RAY_IS_ERR(v)) return v;
```

### ray_str_vec_get

Returns a pointer to the string data at index `idx` and writes the length to `*out_len`. The pointer is borrowed from the vector's payload or pool: valid until the vector is written or released, and not freed. A null element is the empty string (length 0). Returns `NULL` for a vector that is not RAY_STR or an index out of range. The string is not null-terminated.

```c
const char* ray_str_vec_get(ray_t* vec, int64_t idx, size_t* out_len);

size_t len;
const char* s = ray_str_vec_get(v, 0, &len);
if (s) printf("%.*s\n", (int)len, s);
```

### ray_str_vec_set

Replaces the string at index `idx`. Uses COW if the vector is shared, and has the growing writes' contract (the vector taken on success, untouched on failure). A shared or file-mapped pool is copied only for a string longer than 12 bytes: a shorter one, and so the null (`"", 0`), is stored in its cell and leaves the pool shared. The old pool data is not reclaimed immediately; use `ray_str_vec_compact()` to reclaim unused pool space.

### ray_str_vec_insert_at

Inserts a string at index `idx` (in `[0, len]`), copied from `s`. A growing write, like `ray_vec_insert_at`: on success it takes the caller's vector and answers the new one, so release the answer and not the input. On a failure (a vector that is not RAY_STR, an index out of range, no memory) it answers an owned error and leaves the vector untouched and still the caller's. `ray_str_vec_insert_at_take` releases it on a failure instead.

Until [#1942](https://github.com/RayforceDB/rayforce/issues/1942) it borrowed the vector. A caller that released the vector itself after the call must stop: that release is now a stale one.

```c
ray_t* ray_str_vec_insert_at(ray_t* vec, int64_t idx, const char* s, size_t len);

v = ray_str_vec_insert_at_take(v, 0, "front", 5);
if (RAY_IS_ERR(v)) return v;
```

```c
ray_t* ray_str_vec_set(ray_t* vec, int64_t idx, const char* s, size_t len);
```

### ray_str_vec_compact

Rebuilds the string pool, removing unreferenced data and compacting live strings. Use after many `ray_str_vec_set()` calls that leave dead pool entries. A growing write: it takes the vector on success and leaves it untouched on failure. On a slice view, which reads its parent's pool, it answers an owned vector holding only the view's strings and leaves the parent as it was.

```c
ray_t* ray_str_vec_compact(ray_t* vec);
```

## List API

Lists are heterogeneous containers holding `ray_t*` pointers. Used for table column lists, function argument lists, and mixed-type collections.

### ray_list_new

Creates an empty list with initial capacity for `capacity` items.

```c
ray_t* ray_list_new(int64_t capacity);
```

### ray_list_append

Appends an item to the list. The item is retained: the list takes a reference of its own, and the caller keeps and releases its own. For the list, a growing write: on success it takes the caller's list and answers it or its grown copy; on failure it answers an owned error and leaves the list the caller's (`ray_list_append_take` releases it instead).

```c
ray_t* ray_list_append(ray_t* list, ray_t* item);
```

### ray_list_get

Returns the item at index `idx`, borrowed: the list's own reference, not released by the caller, valid while the list holds it (until that slot is set or the list released). Returns `NULL` if out of range.

```c
ray_t* ray_list_get(ray_t* list, int64_t idx);
```

### ray_list_set

Replaces the item at index `idx`. The new item is retained (the caller keeps its own reference) and the old one released. For the list, the growing writes' contract: taken on success, untouched on a failure such as an index out of range.

The new item is retained before the old one is released, so an item that only the slot, or only the old item, holds is kept; setting a slot to the item it already holds changes nothing ([#1941](https://github.com/RayforceDB/rayforce/issues/1941)).

```c
ray_t* ray_list_set(ray_t* list, int64_t idx, ray_t* item);
```

## Table API

Tables are the primary data structure: a list of named columns (vectors) with a shared row count. Column names are symbol IDs from the global intern table.

### ray_table_new

Creates an empty table with capacity for `ncols` columns. Columns are added with `ray_table_add_col()`. A negative `ncols` answers a `range` error.

```c
ray_t* ray_table_new(int64_t ncols);
```

### ray_table_add_col

Adds a named column to the table. The `name_id` is a symbol ID (from `ray_sym_intern()`). The column vector is retained: the caller keeps and releases its own reference. The table is consumed on every path that holds one: on success the answer is the table or its copy, and on failure (a wrong type, a bad column, a failed copy) the input is released and an owned error answered. A `NULL` or error `tbl` is answered unchanged.

```c
ray_t* ray_table_add_col(ray_t* tbl, int64_t name_id, ray_t* col_vec);

int64_t name = ray_sym_intern("price", 5);
tbl = ray_table_add_col(tbl, name, price_vec);
```

Unlike Rayfall's `table`, which refuses a repeated or empty name and columns of
different lengths with a `domain` error, this function checks neither: it allows
duplicate or empty names and columns of different lengths. The caller must
ensure distinct, nonempty names and equal row counts before using the finished
table; see [Caller obligations](#caller-obligations). See
[Column Name Management](../data-types/collections.md#column-name-management)
for renaming and serialization.

### ray_table_get_col

Looks up a column by symbol ID. Returns the column vector, borrowed: not released by the caller, valid while the table lives and that column is not replaced. Returns `NULL` if not found, for a value that is not a table, and also for an encoded column that fails to decode (use `ray_table_col` to get that error).

```c
ray_t* ray_table_get_col(ray_t* tbl, int64_t name_id);
```

### ray_table_ncols

Returns the number of columns in the table.

```c
int64_t ray_table_ncols(ray_t* tbl);
```

### ray_table_nrows

Returns the number of rows (length of the first column). Returns 0 if the table has no columns. It reads the first column only and does not compare the others; see [Caller obligations](#caller-obligations).

```c
int64_t ray_table_nrows(ray_t* tbl);
```

#### Complete table example

This standalone program uses only the public header. The three column names
are distinct and nonempty by construction. For names supplied at runtime,
see [Caller obligations](#caller-obligations).

```c
#include <rayforce.h>
#include <stdio.h>

int main(int argc, char** argv) {
    ray_runtime_t* runtime = ray_runtime_create(argc, argv);
    if (!runtime) return 1;

    int status = 1;
    const char* products[] = {"Widget", "Gadget", "Doohickey"};
    const uint32_t lengths[] = {6, 6, 9};  /* bytes per string */
    ray_t* columns[] = {
        ray_vec_from_raw(RAY_I64, (int64_t[]){1, 2, 3}, 3),
        ray_vec_from_raw(RAY_F64, (double[]){9.99, 19.99, 29.99}, 3),
        ray_str_vec_from_parts(products, lengths, NULL, 3)
    };
    int64_t names[] = {
        ray_sym_intern("id", 2),
        ray_sym_intern("price", 5),
        ray_sym_intern("name", 4)
    };

    ray_t* tbl = ray_table_new(3);
    if (!tbl || RAY_IS_ERR(tbl)) goto cleanup;
    for (int i = 0; i < 3; i++) {
        if (names[i] <= 0 || !columns[i] || RAY_IS_ERR(columns[i]))
            goto cleanup;
        /* Consumes tbl even on failure. We still own each column. */
        tbl = ray_table_add_col(tbl, names[i], columns[i]);
        if (!tbl || RAY_IS_ERR(tbl)) goto cleanup;
    }

    {   /* Scoped so no goto above jumps past its initialization. */
        ray_t* err = ray_table_validate_rectangular(tbl, "build_table");
        if (err) {
            ray_error_free(err);
            goto cleanup;
        }
    }
    printf("cols: %lld, rows: %lld\n",
           (long long)ray_table_ncols(tbl), (long long)ray_table_nrows(tbl));
    /* Output: cols: 3, rows: 3 */
    status = 0;

cleanup:
    for (int i = 0; i < 3; i++) {
        if (RAY_IS_ERR(columns[i])) ray_error_free(columns[i]);
        else ray_release(columns[i]);
    }
    if (RAY_IS_ERR(tbl)) ray_error_free(tbl);
    else ray_release(tbl);
    ray_runtime_destroy(runtime);
    return status;
}
```

### Caller obligations

The C builder checks less than Rayfall's constructors. Before a table built in C is queried, saved or shared, the caller must check two things:

- **Column names are distinct and nonempty.** Symbol ID `0` is the empty name: `ray_sym_intern("", 0)` returns `0`. A lookup (`ray_table_get_col`, `ray_table_col`) answers the first column with a given ID, so a repeated name hides the others. No public function checks names. Check them with `ray_table_col_name`, as in the example below.
- **Every column has the same row count.** `ray_table_validate_rectangular(tbl, context)` checks that each column is list- or vector-like, that the schema and column counts agree, and that the row counts are equal. It does not check names. It borrows `tbl`. A `NULL` answer means the table is well formed. Otherwise the answer is a new owned error whose message begins with `context`; free it with `ray_error_free`. When memory runs short the answer may be `RAY_OOM_OBJ` (`ray_err_code` answers `"oom"`) or an error made without its message; either way `ray_err_msg` answers `NULL`, so fall back to `ray_err_code`.

Rayfall's `table` refuses both cases with a `domain` error. `xcol`, `xcols` and `xkey` refuse a repeated or empty name among the names they are given, also with a `domain` error, but do not compare row counts; see [Tables](../data-types/collections.md#tables).

```c
/* 1 when every column name is distinct and nonempty, else 0. */
static int table_names_ok(ray_t* tbl) {
    int64_t n = ray_table_ncols(tbl);
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ray_table_col_name(tbl, i);
        if (id == 0) return 0;                  /* the empty name */
        for (int64_t j = 0; j < i; j++)
            if (ray_table_col_name(tbl, j) == id) return 0;
    }
    return 1;
}

/* Before the finished table is queried, saved or shared: */
ray_t* err = ray_table_validate_rectangular(tbl, "build_table");
if (err) {
    /* ray_err_msg is NULL for an error with no message and for RAY_OOM_OBJ;
     * ray_err_code is never NULL for an error. */
    const char* msg = ray_err_msg(err);
    fprintf(stderr, "%s\n", msg ? msg : ray_err_code(err));
    ray_error_free(err);  /* msg points into err: use it before this */
} else if (!table_names_ok(tbl)) {
    /* rebuild the table with distinct, nonempty names */
}
```

## Error Handling

Rayforce uses two error mechanisms: `ray_err_t` enum return codes for non-pointer functions, and error objects (`RAY_ERROR`) for pointer-returning functions.

### ray_error

Creates an error object with a code of at most 7 ASCII bytes and a formatted message. The error object is a `ray_t` with `type == RAY_ERROR`. Use `RAY_IS_ERR()` to test return values.

The error owns its message. The formatted text, at most 255 bytes, is copied into the error's own block, so it lives as long as the error and is freed with it by `ray_error_free`, on whichever thread frees it. Errors raised later, on this thread or another, do not change it. With `fmt == NULL` the error has no message, except that `fpenv` supplies a default explanation. The message is also left as the thread's last message, `ray_error_msg()`.

```c
ray_t* ray_error(const char* code, const char* fmt, ...);

/* Create a type error */
return ray_error("type", "expected I64, got F64");
```

### ray_err_code / ray_err_msg

`ray_err_code(err)` is the error's code, NUL-terminated, or `NULL` when `err` is not an error. The text is static: one copy of each distinct code, never freed and valid for the life of the process, also after the error is freed and on any thread. Two answers can be held at once (`strcmp(ray_err_code(a), ray_err_code(b))` compares the two codes), and equal codes answer the same pointer. There is no limit on the number of distinct codes: a peer can send any over IPC, and each costs 32 to 64 bytes, kept for the process. Only when no memory is left to keep a new code does `ray_err_code` answer the static `"error"`. `ray_err_msg(err)` is the message the error was raised with: NUL-terminated, owned by `err` and valid while `err` is. It is `NULL` when the error has none, when `err` is not an error, and for `RAY_OOM_OBJ`, the static error returned when there was no memory to make one.

```c
const char* ray_err_code(ray_t* err);
const char* ray_err_msg(ray_t* err);
```

Serialization (IPC, the journal, and `ray_ser`) writes each error's own message, so a list holding several errors writes each one's text. Deserialization (an IPC reply, and the internal `ray_de`) stops at a list's first error cell: the list reads back as that error alone, with its own code and message, and the other cells are lost. Journal replay drops that error: the internal `ray_journal_replay` stops at the frame with `RAY_JREPLAY_DESER` (after replaying the entries before it), and `.log.replay` fails with `deser`, not with the cell's code or message. A Rayfall program never builds such a list (a caught error is the dict `{code msg}`), so this arises only for lists built in C or read from the wire, such as the `[captured, result]` reply to a `RAY_IPC_FLAG_VERBOSE` request whose result is an error. To send errors as cells, carry each one in the form `try` gives it: a dict with the keys `code` (the symbol of `ray_err_code(err)`) and `msg` (a string of `ray_err_msg(err)`), and free the error object with `ray_error_free`. A list of such dicts round-trips whole. See [A list holding an error value](../storage/ipc.md#a-list-holding-an-error-value).

`ray_error_msg()` is the message of the last error made on the calling thread; for an error object at hand, use `ray_err_msg(err)`.

## Symbols and the environment

### ray_sym_str

Returns the symbol table's own string atom for an id. It is `NULL` for an id that was never interned, before `ray_sym_init`, or when a loaded symbol's string cannot be made (out of memory). The result is borrowed and never released: it lives in the symbol table's arena, where `ray_release` is a no-op. It stays valid until `ray_sym_destroy` or `ray_runtime_destroy`. Later interning grows the table but never moves an atom, so the atom may be kept while other threads intern. What can move is the array `ray_sym_strings_borrow` hands out.

```c
ray_t* ray_sym_str(int64_t id);

ray_t* s = ray_sym_str(ray_sym_intern("price", 5));
printf("%.*s\n", (int)ray_str_len(s), ray_str_ptr(s));   /* nothing to release */
```

### ray_env_get / ray_env_set

`ray_env_get` returns the value bound to a name, borrowed: the binding's own reference, or `NULL` when the name is unbound. It stays valid until the name is rebound or removed, by a later `ray_env_set` or by Rayfall that sets it. For a dotted name (`a.b`) the result points into the container bound to `a`, so it also ends when `a` is rebound or written. Retain it to keep it past that.

`ray_env_set` binds a name to a value and retains it: the caller keeps and releases its own reference. The value bound before is released. It answers `RAY_OK`, or an error code such as `RAY_ERR_RESERVED` for a reserved name, with the binding unchanged; either way the caller still releases its value.

```c
ray_t*    ray_env_get(int64_t sym_id);
ray_err_t ray_env_set(int64_t sym_id, ray_t* val);

ray_t* t = make_table();
ray_env_set(ray_sym_intern("t", 1), t);
ray_release(t);                              /* the binding keeps its own */
ray_t* got = ray_env_get(ray_sym_intern("t", 1));   /* borrowed: not released */
```

Neither is safe against a concurrent call on another thread without the caller's own lock.

## Serialization

### ray_ser

```c
ray_t* ray_ser(ray_t* obj);
```

`ray_ser` borrows `obj`, including `NULL` or an error value. The caller can reuse or release the input after the call, even on failure. Free an input error separately with `ray_error_free`. For a lazy value each call requests materialization once, reusing a cached result or failure when available.

On success the caller owns a `RAY_U8` vector containing the complete frame produced by `ser` in this build. The bytes remain valid after the input is released. Release the vector with `ray_release`. Frame compatibility across revisions is not guaranteed.

If serialization or materialization fails, `RAY_IS_ERR(result)` is true. Read the owned error with `ray_err_code(result)` and `ray_err_msg(result)`, then free it with `ray_error_free(result)`. The error keeps its own message, if any, even after later errors or `ray_error_clear()`. The thread's last message can change independently.

## Formatting

### ray_fmt

Returns the text of a value as an owned string atom, or an owned error. It borrows `obj`. An error given as `obj` is formatted like any value, not answered. `mode` selects the form:

| `mode` | Form |
|---|---|
| 0 | Compact, on one line: `(list 1 "a b" sym 7)`. The form Rayfall's value comparisons read. |
| 1 | The REPL's display: `(1 "a b" sym 7)`, with long vectors, lists and tables cut short (`..`). |
| 2 | The same display without row or column limits. |
| 3 | Round-trip: parseable and type-preserving, `(list 1 "a b" (as 'SYM "sym") 7i)`. A value it cannot write that way is an error. |

Other values of `mode` are not defined.

```c
ray_t* ray_fmt(ray_t* obj, int mode);

ray_t* s = ray_fmt(v, 3);
if (RAY_IS_ERR(s)) { ray_error_free(s); return; }
printf("%.*s\n", (int)ray_str_len(s), ray_str_ptr(s));
ray_release(s);
```

## IPC client

### ray_ipc_connect_with

`ray_ipc_connect` with every option `.ipc.open` takes. Start from `RAY_IPC_OPEN_OPTS_DEFAULT` and set the fields you want. A zeroed struct is not the default, because a `compress_threshold` of 0 compresses every frame. `opts` is read during the call only. `NULL` takes the defaults, which open the same connection as `ray_ipc_connect(host, port, user, password, 0)`. The return values are the same as for `ray_ipc_connect`: a handle, or a negative `RAY_IPC_ERR_*` code. A `transport` that is not one of `RAY_IPC_XPORT_*` returns `RAY_IPC_ERR_TRANSPORT` (-7) before any socket is opened.

| Field | Meaning |
|---|---|
| `timeout_ms` | `> 0` bounds the TCP connect, the handshake and a transport upgrade. `<= 0` takes the default (5 s). |
| `compress_threshold` | Frames this side sends with a payload over this many bytes go compressed when that makes them smaller. `0` compresses every frame and `RAY_IPC_COMPRESS_NEVER` none. `RAY_IPC_COMPRESS_AUTO` decides from the peer: never for a loopback or UNIX-domain peer, and above 2000 bytes for any other. |
| `keepalive_ms` | Dead-peer detection. `RAY_IPC_KEEPALIVE_AUTO` sets kernel keepalive with a budget of `RAY_IPC_KEEPALIVE_DEFAULT_MS` (60 s). `RAY_IPC_KEEPALIVE_OFF` (or any value below 0) sets none. `n > 0` sets keepalive with a budget of `n` ms: the first probe after `n/2` ms idle, then 3 probes `n/6` ms apart, each between 1 s and 32767 s. It also bounds data left unacknowledged (`TCP_USER_TIMEOUT` where the system has it), so a peer that stops reading for `n` ms counts as dead. A peer found dead is closed and its close hook runs. If the system refuses an option, the connection opens without it. |
| `transport` | `RAY_IPC_XPORT_AUTO` takes the process policy. `RAY_IPC_XPORT_TCP` stays on TCP. `RAY_IPC_XPORT_SHM` and `RAY_IPC_XPORT_RDMA` move the connection to shared memory or RDMA. If the peer refuses that transport or it is not available here, the call returns `RAY_IPC_ERR_TRANSPORT` and closes the connection instead of leaving it on TCP. |

`ray_ipc_xport_policy_set(policy)` sets the process policy (`.ipc.transport`) to one of `RAY_IPC_XPORT_*`. That policy is what `RAY_IPC_XPORT_AUTO` connections ask for, and what this process's listeners offer their clients. The call returns `false` and changes nothing for any other value. `ray_ipc_xport_policy_get()` reads the policy back. `ray_runtime_destroy` resets it to `RAY_IPC_XPORT_AUTO`.

```c
typedef struct {
    int    timeout_ms;
    size_t compress_threshold;
    int    keepalive_ms;
    int    transport;
} ray_ipc_open_opts_t;

int64_t ray_ipc_connect_with(const char* host, uint16_t port,
                             const char* user, const char* password,
                             const ray_ipc_open_opts_t* opts);
int     ray_ipc_xport_policy_get(void);
bool    ray_ipc_xport_policy_set(int policy);

ray_ipc_open_opts_t o = RAY_IPC_OPEN_OPTS_DEFAULT;
o.keepalive_ms = 10000;                      /* a dead peer is noticed within ~10 s */
int64_t h = ray_ipc_connect_with("10.0.0.5", 5000, NULL, NULL, &o);
if (h < 0) { /* a RAY_IPC_ERR_* code */ }
```

### ray_ipc_send / ray_ipc_send_timeout / ray_ipc_send_verbose / ray_ipc_send_async

Every send borrows `msg`: the caller releases it after the call, whatever the answer. A lazy value is materialised on a copy. An error given as `msg` is sent or refused like any value, never answered, so the caller frees it too. The synchronous sends answer an owned reply, or an owned error: a closed connection, a timeout, or the server's own error, with its frames in `ray_err_trace`. `ray_ipc_send_timeout` with `timeout_ms > 0` bounds writing the request (after any bytes already queued on the connection) and waiting for the reply, not the whole call. Writing is cut off at the deadline. The wait only checks it, after a turn of reading finds nothing more on the connection: a message from the peer evaluated meanwhile is not interrupted, so the call can return later than `timeout_ms`, with the reply if it arrived meanwhile. A turn that stops at its bound instead is followed by the next one without a check, so a peer that keeps the connection full leaves the call with no wall-clock bound. On expiry it sends the peer a best-effort cancel, closes the connection (`on.close` fires) and answers an `io` error. `timeout_ms <= 0` waits with no deadline, like `ray_ipc_send`. See the deadline under [`.ipc.send`](../namespaces/ipc.md#ipc-send). `ray_ipc_send_verbose` answers a two-element list: the text the server's evaluation printed, and its result (an error object when the evaluation failed). A server out of memory for the list answers the bare result instead, so check the reply's type. `ray_ipc_send_async` answers a `ray_err_t`, with nothing to free: `RAY_ERR_IO` when the handle names no open connection, the message cannot be framed, or the write fails, and the error's own code when a lazy `msg` fails to materialise. It has no deadline: after any bytes already queued on the connection, it blocks until the socket (or the ring of a shared-memory or RDMA connection) takes the message, however long the peer takes to read. `.ipc.post` does the same. The one exception is the close hook of a connection closed by anything other than `ray_ipc_close` (`.ipc.close`) or the runtime shutting down: by the peer, by a full queue, or by this side over a failure such as an expired `ray_ipc_send_timeout`, a refused cancel or a failed write. There it answers `RAY_ERR_IO` instead of waiting when bytes are still queued or the message cannot go out at once; see [`.ipc.close`](../namespaces/ipc.md#ipc-close).

```c
ray_t*    ray_ipc_send(int64_t handle, ray_t* msg);
ray_t*    ray_ipc_send_timeout(int64_t handle, ray_t* msg, int64_t timeout_ms);
ray_t*    ray_ipc_send_verbose(int64_t handle, ray_t* msg);
ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg);

ray_t* q = ray_str("(+ 40 2)", 8);
ray_t* r = ray_ipc_send(h, q);
ray_release(q);                              /* borrowed by the send */
if (RAY_IS_ERR(r)) { ray_error_free(r); return; }
ray_release(r);
```

### ray_ipc_handle_serial / ray_ipc_close_serial

A handle is a slot number. Once its connection is closed, by either side or by an expired deadline, the next connection opened or accepted may take the same number. A handle kept for later, in a table of subscribers for example, is told from that newer connection by its serial.

`ray_ipc_handle_serial` answers the serial of the open IPC connection at `handle`, inbound or outbound. The handle is looked up in the same poll as for `ray_ipc_send`: the poll of the hook or request running on this thread, otherwise the poll attached to the runtime. A connection's serial is never 0. It stays the same for the connection's whole life, and no other connection in the process gets it. The call answers 0 when `handle` names no open IPC connection there: a closed or unused handle, a listener, or no poll attached. A serial is a plain number. There is nothing to free, and keeping it does not keep the connection open.

`ray_ipc_close_serial` closes `handle` as `ray_ipc_close` does, and the close hook runs. It does so only when `ray_ipc_handle_serial(handle)` equals `serial` at the time of the call. Otherwise it does nothing, and it always does nothing for serial 0. So a serial kept from a closed connection never closes a newer connection on the same handle. Call both functions on the thread that runs the handle's poll, as for `ray_ipc_close`.

```c
uint64_t ray_ipc_handle_serial(int64_t handle);
void     ray_ipc_close_serial(int64_t handle, uint64_t serial);

uint64_t s = ray_ipc_handle_serial(h);       /* while h is open; 0 if not */
/* ... h may close, and a new connection may take its number ... */
ray_ipc_close_serial(h, s);                  /* closes h only if it is still s */
```

### RAY_IS_ERR(p)

Macro. Tests whether a `ray_t*` is an error object. Safe to call on `NULL`. Returns `true` if `p` is non-null and has `type == RAY_ERROR`.

```c
ray_t* result = ray_execute(g, root);
if (RAY_IS_ERR(result)) {
    printf("Error: %s\n", ray_err_code(result));
    ray_error_free(result);
    return 1;
}
```

#### Error codes

| Code | Enum | Description |
|---|---|---|
| `RAY_OK` | 0 | Success |
| `RAY_ERR_OOM` | 1 | Out of memory |
| `RAY_ERR_TYPE` | 2 | Type mismatch |
| `RAY_ERR_RANGE` | 3 | Index out of range |
| `RAY_ERR_LENGTH` | 4 | Length mismatch |
| `RAY_ERR_RANK` | 5 | Rank error |
| `RAY_ERR_DOMAIN` | 6 | Domain error (invalid value) |
| `RAY_ERR_NYI` | 7 | Not yet implemented |
| `RAY_ERR_IO` | 8 | I/O error |
| `RAY_ERR_SCHEMA` | 9 | Schema mismatch |
| `RAY_ERR_CORRUPT` | 10 | Data corruption |
| `RAY_ERR_CANCEL` | 11 | Operation cancelled |
| `RAY_ERR_PARSE` | 12 | Parse error |
| `RAY_ERR_NAME` | 13 | Name not found |
| `RAY_ERR_LIMIT` | 14 | Limit exceeded |
| `RAY_ERR_RESERVED` | 15 | Reserved name |
| `RAY_ERR_VERSION` | 16 | Version mismatch |
| `RAY_ERR_FPENV` | 17 | Unsupported floating-point controls |
| `RAY_ERR_ACCESS` | 18 | Refused in restricted mode |
