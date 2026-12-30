# Namespaces

Rayfall's builtins are organised under dotted namespaces. Names beginning with `.` are reserved — user code cannot shadow them with `set` or `let` (the only exception being the five `.ipc.on.*` hook slots). Each page below documents every builtin in that namespace: arity, restricted-mode flag, signature, semantics, and at least one worked example.

## Reference

| Namespace | Purpose |
|---|---|
| [`.attr.*`](../queries/attributes.md) | Column attribute control: `set`, `get`, `drop` (e.g. `sorted`). |
| [`.col.*`](col.md) | Foreign-key style column-to-table linking and dotted dereference. |
| [`.csv.*`](csv.md) | CSV import/export — in-memory, splayed-on-disk, and partitioned variants. |
| [`.db.*`](db.md) | On-disk table I/O: splayed and partitioned `get` / `set`. |
| [`.emb.*`](emb.md) | Embeddings and vector search: distances, exact `knn`, the HNSW index and `ann`. |
| [`.fs.*`](fs.md) | Filesystem metadata: `size`, `list`. |
| [`.graph.*`](graph.md) | Graph builders and algorithms (PageRank, Louvain, Dijkstra, MST, BFS/DFS, expand, …). |
| [`.idx.*`](idx.md) | Accelerator indexes: bloom, hash, sort, zone. |
| [`.json.*`](json.md) | JSON text in and out: `parse`, `get` (one field of a string column), `format`. |
| [`.ipc.*`](ipc.md) | Client IPC (TCP, moving to shared memory or RDMA when both sides can), the transport policy, and the server connection-hook accessor. |
| [`.log.*`](log.md) | Write-ahead log: open, write, sync, snapshot, roll, replay, validate. |
| [`.mc.*`](../storage/ipc.md#multicast) | Multicast topics: subscribe, unsubscribe, publish, stats. |
| [`.mem.*`](mem.md) | Value sizing and scoped time/allocation measurement. |
| [`.os.*`](os.md) | Process environment: `getenv`, `setenv`. |
| [`.parquet.*`](parquet.md) | Parquet metadata, reads, lazy queries, callbacks, native imports, and flat writes. |
| [`.repl.*`](repl.md) | Interactive REPL control — attach the local REPL to a remote server. |
| [`.sys.*`](sys.md) | System info and shell-style commands: build, info, mem, prof, profile, querylog, gc, exec, listen, timeit, env, cmd. |
| [`.time.*`](time.md) | Monotonic clock, timer scheduler and sleep. |

## Restricted-mode summary

When the server is started with `-U <password>`, the following dotted builtins are blocked (return an `access` error) for IPC peers — see [IPC restricted mode](../storage/ipc.md). Page-level admonitions on each namespace flag the exact builtins that carry the `RAY_FN_RESTRICTED` attribute.

- `.csv.read`, `.csv.write`, `.csv.splayed`, `.csv.parted`
- `.db.splayed.set`, `.db.splayed.append`, `.db.parted.fill`, `.db.parted.append`
- `.ipc.open`, `.ipc.close`, `.ipc.send`, `.ipc.send.cb`, `.ipc.post`, `.ipc.txlimit`, `.ipc.transport`, `.ipc.defer`, `.ipc.reply`, `.ipc.reply.err`, `.ipc.rxtime`, `.ipc.hangup`
- `.log.open`, `.log.posts`, `.log.replay`, `.log.roll`, `.log.snapshot`, `.log.close`, `.log.purge`
- `.mc.pub`
- `.os.getenv`, `.os.setenv`
- `.parquet.meta`, `.parquet.read`, `.parquet.scan`, `.parquet.each`, `.parquet.splayed`, `.parquet.parted`, `.parquet.write`
- `.repl.connect`, `.repl.disconnect`, `.repl.definition`
- `.sys.exec`, `.sys.cmd`, `.sys.listen`, `.sys.listeners`, `.sys.querylog.enable`, `.sys.join.par.min`, `.sys.profile.enable`, `.sys.profile.reset`, `.sys.trust`
- `.time.timer.set`, `.time.timer.del`, `.time.sleep`

`.attr.*`, `.col.*`, `.graph.*`, `.idx.*`, `.json.*`, `.mem.*`, and pure read/inspect builtins (`.db.splayed.get`, `.db.parted.get`, `.db.parted.tables`, `.fs.size`, `.fs.list`, `.log.write`, `.log.sync`, `.log.validate`, `.sys.build`, `.sys.info`, `.sys.mem`, `.sys.prof`, `.sys.profile`, `.sys.querylog`, `.sys.querylog.stats`, `.sys.querylog.timing`, `.sys.querylog.refusals`, `.sys.gc`, `.sys.env`, `.sys.args`, `.sys.timeit`, `.ipc.handle`, `.ipc.handles`, `.ipc.arrived`, `.time.mono`, `.time.utc`, `.time.local`) are always available.
