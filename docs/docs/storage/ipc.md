# IPC & Serialization

TCP client-server IPC with binary serialization, delta compression, and sync/async messaging.

!!! note "New to IPC?"
    Start with the [IPC Guide](../guides/ipc.md) for a hands-on walkthrough of server setup, remote queries, authentication, and multi-process patterns. This page is a technical reference.

## Overview

Rayforce provides a complete IPC system for client-server communication. A server listens on a TCP port, accepts connections, and evaluates queries sent by clients. The wire format uses the same compact binary serialization for all Rayforce types, with automatic delta/RLE compression for large payloads.

## Server Mode

Start Rayforce as an IPC server with the `-p` flag:

```bash
# Start server on port 5000
./rayforce -p 5000

# Run a script first, then serve
./rayforce -p 5000 init.rfl

# Server with authentication required
./rayforce -p 5000 -u mypassword

# Server with authentication + read-only restriction
./rayforce -p 5000 -U mypassword
```

The server runs in the same thread as the REPL. IPC connections are processed between REPL inputs. Which REPL runs, if any, depends on stdin and stdout (see [Starting the REPL](../language/repl.md#starting-the-repl)):

| `-p` with | What happens to stdin |
|---|---|
| no script, no `-i`, stdin **and** stdout both not terminals | **Server-only mode.** Prints `no terminal — running in server-only mode` on stderr and runs only the IPC poll loop; stdin is never read or evaluated. This is the shape for systemd `Type=simple`, Docker without `-it`, or `nohup ... > log 2>&1 &`. |
| stdin a terminal (after the script, if one succeeded or `-i` is given) | The interactive REPL, serving IPC between inputs. Ctrl-D exits the process and the listener closes with it. |
| stdin not a terminal, and stdout a terminal, or `-i`, or a script that succeeded | The [pipe-mode](../language/repl.md#pipe-mode) line REPL: each balanced submission is evaluated and its one result printed, errors go to stdout. At EOF the server keeps running until stopped. |

Stdin alone picks the interactive or the pipe-mode REPL; stdout is looked at only to choose server-only mode. Non-terminal stdio alone does not select server-only mode: without `-p` there is no listener, and piped stdin (with no script, or after one with `-i`) is read by the pipe-mode REPL, which exits 0 at EOF. A script run without `-p` or `-i` prints only its last value and exits, with code 1 if it fails, and ignores other piped stdin. With `-p` and a script but no `-i`, a script that fails to parse or evaluate is fatal: the listener closes and the process exits non-zero.

```bash
# Server-only: the notice on stderr, stdin not evaluated
printf '(println "never")\n' | ./rayforce -p 5000 > server.log 2>&1 &
```

## Handshake

Every IPC connection opens with a 2-byte exchange before any framed payload flows: `{ wire_version, capabilities }`. The client sends its `RAY_SERDE_WIRE_VERSION` and its capabilities; the server replies with its own wire version and a byte whose low bit is `0x01` if password auth is required, `0x00` otherwise. Either side will drop the connection if the peer's first byte doesn't match — this is what prevents a new peer from ever writing a newer-format payload to a peer that couldn't parse it. Since v4, a server that drops a client this way first replies `{ its wire_version, 0x00 }` and logs both versions, so the client reports `wire version mismatch` rather than a connection reset. A v3 server drops without a reply, so a v4 client connecting to it sees the connection reset.

The high four bits of the second byte are capabilities. A client that can move a connection off TCP sets `0x10` (`RAY_IPC_CAP_XPORT`); a server that can too answers with the bit set, in the same byte as the auth flag. A server only ever sets capability bits when the client advertised some, so an older client, which sends a zero and refuses any reply byte but `0x00` or `0x01`, never sees one; an older server ignores the client's byte and answers as before, so a newer client simply stays on TCP. See [Transports](#transports).

Every client also sets `0x20` (`RAY_IPC_CAP_ETRACE`): it takes errors with the server's frames. A server that knows the bit answers it, and then an error it replies with carries a trace record (see [Errors with the server's frames](#errors-with-the-servers-frames)). A server that does not know the bit leaves it out of its answer and sends errors as before, and a client that does not set it (an older one, or a peer that sends a zero) gets errors as before from any server. No version changes: both directions keep working with peers on either side of the change.

## Transports { #transports }

A connection between two Rayforce processes starts on TCP and, once the handshake has shown that both sides can, moves to a faster road for its bytes. The frames stay exactly the same — header, serialised payload, sync/async/response semantics, hooks, journaling, restricted mode — only where the bytes travel changes. The TCP socket stays open and carries nothing more; it is how either side learns that the peer has gone.

| Transport | When | How |
|---|---|---|
| `shm` | Both processes are on one host (the client's loopback or any address of the host; the two compare the kernel's boot identity). Linux. | The server creates a memory file holding a 16 MB ring per direction and two eventfds, and offers them under a one-use token. The client presents the token on the server's private abstract Unix socket, from the same user (checked by peer credentials), and receives the descriptors. Each side copies frames into its ring and the peer copies them out; a side with nothing to do says it sleeps and is woken through its eventfd, so a busy pair makes no system calls. A ring's pages are taken as it is first written and kept until the connection closes, so a connection that has carried only small messages holds little; a server makes at most 2 GB of rings at once (63 connections), and a connection past that is refused the move and stays on TCP. The memory file is sealed at its size, so a client cannot shrink it under the server. |
| `rdma` | The hosts differ, and both have an active RDMA port (InfiniBand, or RoCE v2 over Ethernet) with the verbs library installed. Linux. | Each side registers a 64 MB receiving ring and tells the peer its queue pair and the ring's key. A sender copies a frame into its staging ring and writes it into the peer's ring with one RDMA write whose immediate value counts the bytes; the receiver returns space the same way. Completions are polled briefly, then awaited through the completion channel. Registered memory is pinned, so it is bounded: a peer may describe a ring of 1 MB to 64 MB (the staging that mirrors it is no larger than this side's own ring), a server holds at most 2 GB of endpoints at once (16 connections, counting each one's ring and its largest staging), at most 16 answered and not yet confirmed, and one the client has not confirmed within 10 s is dropped; a connection past any of these is refused the move and stays on TCP. The library is loaded the first time a connection wants it, so a build with the verbs headers runs unchanged on a host without the library. |
| `tcp` | Everything else: an older peer, a host without the facilities, a policy of `tcp`, or a refusal. | As before. |

The client asks after the handshake, in one `UPGRADE` frame (message type 3) carrying its host identity or its RDMA record; the server answers with an offer, its own record, or a refusal. The server moves first: for shared memory once the descriptors have been handed over on the side channel (a client the server will not serve there, another user's for instance, or one past the side channel's limit of 64 waiting connections, is told so and stays on TCP; a side connection that shows no token within 5 s is dropped), for RDMA once the client has written one empty probe into the server's ring and said so, which is the only proof that the two fabrics reach each other. Each direction then switches on its own, marked by one last frame its writer sends on TCP: the server writes to the rings from its marker on but reads TCP until the client's; the client, reading the server's marker, reads the rings from then on, sends its own marker after whatever it had queued, and writes to the rings too. Frames written while the other side is still moving — an `.ipc.on.open` greeting, a post an `.ipc.on.async` hook makes while the client negotiates, the reply to it — are read on the road they were written to, in order, so nothing is lost or reordered across the switch, and a connection that cannot move stays on TCP exactly as before. A moved connection no longer compresses its payloads unless `.ipc.open` asked for a threshold explicitly: nothing crosses a network any more, so compression would only cost the CPU. A cancel (Ctrl-C, or an `.ipc.send` deadline) still travels as one urgent byte on the socket; on a moved connection that byte carries the number of the request it cancels, so one that arrives after its answer is dropped instead of cancelling the next request, as reading the next request past it does on TCP. The number is one byte, so the client keeps at most one cancel unconfirmed: the server's next reply after it takes the byte carries the flag `0x08`. Until then a cancel for another request is not sent (Ctrl-C closes the connection instead, with `cancel`), and a request that would carry the unconfirmed number again closes the connection (`io`), so a byte held up in the network can never cancel a request it was not for.

What this process offers and asks for is its policy, `(.ipc.transport)`: `auto` (the default), `tcp`, `shm` or `rdma`; a `transport` option on `.ipc.open` overrides it for one connection and, when it names a transport the link cannot take, fails the open with `io` instead of silently staying on TCP. `(.ipc.handle h)` reports where a connection landed as `transport`. See [`.ipc.transport`](../namespaces/ipc.md#ipc-transport).

Measured between two processes on one 28-core host, and between two hosts on FDR InfiniBand (one `(+ 1 2)` round trip; ten million longs sent as a sync argument and fetched as a result; a million-row table of three columns both ways; a thousand async posts), TCP with its default compression against the transport each pair moves to:

| | TCP, two hosts | RDMA | TCP, one host | shared memory |
|---|---:|---:|---:|---:|
| round trip | 27 µs | 6 µs | 16 µs | 3 µs |
| 10M longs to the server | 202 ms | 62 ms | 30 ms | 29 ms |
| 10M longs from the server | 151 ms | 43 ms | 27 ms | 21 ms |
| 1M-row table to the server | 82 ms | 34 ms | 36 ms | 30 ms |
| 1M-row table from the server | 49 ms | 24 ms | 14 ms | 13 ms |
| 1000 async posts | 2.8 ms | 0.7 ms | 0.6 ms | 0.3 ms |

Across hosts the link was the limit and the transport removes it; on one host loopback TCP never compresses and the kernel copies at memory speed already, so what shared memory buys there is the round trip (no socket, no wakeup through the kernel while both sides are busy) — the bulk transfers are bounded by serialising and copying the values, which both transports still do into and out of their rings.

## Authentication

The `-u` and `-U` flags enable password authentication for IPC connections. Clients must provide valid credentials during the handshake or the connection is rejected. The password is at most 253 bytes (`RAY_POLL_PASSWORD_MAX`), the most a client's handshake carries: the server refuses to start with a longer one rather than check a prefix of it, and it compares the whole password a client sends, its length included, in constant time over a fixed 256-byte buffer: only the exact password matches (one trailing NUL, as a client sends, is ignored; more bytes after it, NULs included, are not). A password may contain `:`; the client's user may not, since the credentials are split at their first `:`. Both ends clear their copies of the credentials once the check is done, whether the login is accepted or refused: the client its login buffer, the server the received bytes and its compare buffer, and the server its secret when it shuts down. A login that stops partway, the client gone or the server stopped before all the credentials arrived, has the bytes received so far cleared when its connection closes.

### -u (password required)

```bash
# Server: require password
./rayforce -p 5000 -u secret123
```

```text
; Client: connect with credentials
(set h (.ipc.open "127.0.0.1:5000:admin:secret123"))
(.ipc.send h "(+ 1 2)")
;; => 3
```

All clients must authenticate. The username field is transmitted but not validated — only the password is checked.

### -U (password + restricted mode)

```bash
# Server: require password, restrict IPC to read-only
./rayforce -p 5000 -U secret123
```

In restricted mode, specific builtins that write files, mutate state, or control the server process are blocked for IPC connections. Queries, aggregations, and read-only operations are allowed. The blocked set is the full `RAY_FN_RESTRICTED` builtin list; it includes (but is not limited to):

| Category | Blocked Builtins |
|---|---|
| Mutation | `set`, `del`, `modify`; `update`, `delete`, `insert` and `upsert` on a named target (below) |
| File writes | `write`, `write-bytes`, `.csv.write`, `load`, `.db.splayed.set` |
| File reads | `read`, `read-bytes`, `.csv.read` |
| System | `.sys.exec`, `.os.getenv`, `.os.setenv`, `exit` |
| IPC chaining | `.ipc.open`, `.ipc.close`, `.ipc.send`, `.ipc.post` |

!!! note "Scope"
    Restricted mode blocks every builtin registered with `RAY_FN_RESTRICTED` (the table above is a representative subset). A request binds only in frames it opens itself: a top-level `let` or `times` loop variable, which would bind in the global frame, is refused with `access` just as `set` is, and so is one in a request the server evaluates while its own code waits inside a frame (a request a peer sends back during a sync `.ipc.send`), which would bind into that code's frame. A client therefore cannot rebind a name other code reads or install a [connection hook](ipc-hooks.md). A `let` inside the request's own lambda or `do` block binds a local and is allowed. It does not provide full sandboxing — `select`, `.db.splayed.get`, `.db.parted.get`, and other read operations on already-loaded data or splayed tables remain available.

!!! note "update, delete, insert and upsert"
    These four run on a restricted connection when their target is a table value: `from:` (or `insert`'s and `upsert`'s first argument) evaluates to a table, such as a global read by name, a `select` result or a table the request builds. The form answers a new table and binds nothing. The table it read is unchanged: the form copies every column it writes, as it does on any connection, and a mapped (splayed or parted) table gives a new in-memory table, never a write to its files.

    A target that evaluates to a symbol names a binding: `from: 't`, `(insert 't row)`, or a symbol computed at run time, `from: (first ['t])`. That form would rebind the global or write it in place, so it is refused with `access` before anything runs. So is the three-argument `insert` into a parted table, even into a value, because it grows the table's file symbol domain, which a later save writes to its symfile. A write the form's own expressions try, such as a `set`, a named `update` or a lambda that calls one, is refused where it runs, as anywhere else in the request.

    ```text
    (.ipc.send h "(update {c: (+ a b) from: t})")   ;; => a new table with columns a b c; t unchanged
    (.ipc.send h "(update {c: 0 from: 't})")        ;; => error: access
    ```

Attempting a restricted operation returns an `"access"` error:

```text
;; On a -U server:
(.ipc.send h "(set x 42)")
;; => error: access — restricted

(.ipc.send h "(+ 1 2)")
;; => 3  (queries still work)
```

!!! note "Security note"
    Restriction applies to all dispatch paths including higher-order functions. `(map .sys.exec ["echo hi"])` is also blocked in restricted mode.

The rule covers everything a request evaluates, the server's own functions included. A server verb that must call a restricted builtin itself, such as `.ipc.send` to a peer, can be marked with [`.sys.trust`](../namespaces/sys.md#sys-trust) in the boot script: a restricted client that calls it runs that verb's body unrestricted, and nothing else it sends. The body runs isolated from the request, so the client's own bindings cannot rebind a name it reads. With `-l`/`-L` the mark survives a restart through the journal snapshot, and replay lifts a request's trusted calls only as they ran live (see [`.log.snapshot`](../namespaces/log.md#log-snapshot)).

## Client Builtins

Connect to a running server and send queries from Rayfall:

### .ipc.open

```text
;; Connect to a server (no auth)
(set h (.ipc.open "127.0.0.1:5000"))
;; => 0  (connection handle)

;; Connect with credentials (when server uses -u or -U)
(set h (.ipc.open "127.0.0.1:5000:admin:secret123"))
;; => 0  (connection handle)
```

The format is `"host:port"` for unauthenticated connections, or `"host:port:user:password"` when the server requires authentication. If the server requires auth and no credentials are provided, `.ipc.open` returns an `"access"` error.

### .ipc.send

`.ipc.send` sends any serializable value to the server and returns the result. The server's behavior depends on the payload type:

| Payload type | Server behavior |
|---|---|
| String | Parsed as Rayfall code and evaluated; result returned |
| Any other value | Evaluated directly (identity for data, execution for expressions); result returned |

An optional third argument sets a deadline in milliseconds: `(.ipc.send h "(+ 1 2)" 5000)`. If the reply has not arrived by then, the connection is closed and an `io` error is returned. See [`.ipc.send`](../namespaces/ipc.md#ipc-send).

#### A client that hangs up

A client that gives up on a sync request by closing its connection, for instance a process killed while it waits, leaves nobody to read the answer. The server looks at the connection from the query's checkpoints, at most every 10 ms, and once it finds it closed stops the query as a cancel would: the query ends with `cancel`, its memory and temporary files are released, and the server goes on to the next request. A parallel phase (the workers finishing their share, a sort or join merging) may run on to its end before the cancel takes; it is delayed, never missed. A request that is waiting in a sync send of its own to another server passes the cancel on to that server, as for a Ctrl-C.

A sync client must keep the sending side of its connection open until the reply has arrived. A half-close (`shutdown` of the write side) reads the same as a hang-up and cancels the request; `.time.sleep` in a sync request already ended early on it. An async message is never cancelled this way, since there is no reply to wait for, and neither is a request on a server that journals it (`-l`, `-L`): its frame is in the log before it runs and replay runs it to its end, so it runs to its end live too, except that a `.time.sleep` in it still ends when its client hangs up (#1489).

#### String queries

```text
;; Arithmetic — server parses and evaluates the string
(.ipc.send h "(+ 1 2)")
;; => 3

;; Look up a server-side variable
(.ipc.send h "trades")
;; => <table>

;; Remote select with filter, sort, limit
(.ipc.send h "(select {from: trades where: (> price 100) desc: 'price take: 10})")
;; => top 10 most expensive trades

;; Aggregation by group
(.ipc.send h "(select {from: trades by: sym total: (sum qty) avg_px: (avg price)})")
;; => per-symbol totals
```

#### Expression payloads

Non-string values are evaluated directly on the server via `ray_eval`. Construct executable expressions as lists with builtin function objects as heads. Dict literals are self-evaluating, so column references and expressions inside them are preserved unevaluated until the server processes them:

```text
;; Arithmetic
(.ipc.send h (list + 1 2))
;; => 3

;; Select with filter — dict stays unevaluated, select resolves columns
(.ipc.send h (list select {from: trades where: (> price 200)}))
;; => filtered trades table

;; Aggregation by group
(.ipc.send h (list select {from: trades by: sym total: (sum qty)}))

;; Map a lambda over server-side data
(.ipc.send h (list map (fn [x] (* x 2)) (list til 10)))
;; => [0 2 4 6 8 10 12 14 16 18]
```

For dynamic queries, substitute values into the dict at construction time:

```text
(set threshold 200)
(.ipc.send h (list select {from: trades where: (list > (quote price) threshold)}))
;; => trades where price > 200
```

The query is assembled as data: while the `(list ...)` is built, `(quote price)` evaluates to the literal symbol `'price`, so the predicate becomes `(> 'price threshold)`. A literal symbol that names a from-table column resolves to that column during query evaluation, so `'price` resolves to the `price` column. Writing the tick form `'price`, or a bare `price`, works the same way.

### .ipc.close

```text
;; Close the connection
(.ipc.close h)
```

!!! note "Message types"
    `.ipc.send` uses synchronous messaging — it blocks until the server returns a result. For asynchronous (fire-and-forget) messaging, use `.ipc.post`, which sends without waiting for a response (the C equivalent is `ray_ipc_send_async`).

### .ipc.txlimit

Every connection queues outbound multicast bytes the socket cannot take immediately. `.ipc.post` does not use this queue: it writes its message directly, after whatever is already queued, and waits for the peer to make room when the socket cannot take it. The queue is bounded per connection: a frame that would push the backlog past the limit is refused, and for a multicast subscriber that means it is dropped from the topic and closed, so a lagging consumer learns of the loss explicitly instead of silently missing updates.

```lisp
(.ipc.txlimit)                 ; {bytes:268435456 frames:0} — the process default
(.ipc.txlimit 8388608)         ; 8 MiB per connection, frames unlimited
(.ipc.txlimit 8388608 64)      ; at most 8 MiB or 64 queued frames, whichever first
(.ipc.txlimit h 67108864 0)    ; one connection may hold 64 MiB
(.ipc.handle h)                ; {handle inbound transport limit_bytes limit_frames queued_bytes queued_frames hwm_bytes}
(.ipc.handles)                 ; every open connection: those columns and `opened`, one row each
```

The default is 256 MiB with no frame cap; the minimum is 4 KiB, and `frames` of `0` means unlimited. Changing the default applies to every connection without an override, including ones already open. `.mc.stats` reports the default as `tx_limit_bytes` / `tx_limit_frames` and the largest backlog any connection has held as `tx_hwm_bytes`. `.ipc.txlimit` is restricted: it decides when a peer is dropped.

## Multicast topics { #multicast }

A server can fan one stream of updates out to many connected clients with the `.mc.*` builtins: clients subscribe to a named topic, and the server publishes to it.

| Function | Arity | Flags | Description |
|---|---|---|---|
| `.mc.sub` | variadic (1-2) | — | Subscribe the calling connection to a multicast topic (symbol or string); the filter argument must be null. Returns the sequence number the next publication will carry. A non-null filter raises `nyi`. See [Multicast topics](../storage/ipc.md#multicast) |
| `.mc.unsub` | unary | — | Remove the calling connection's subscription to a topic; null; an unknown topic is not an error |
| `.mc.pub` | binary | restricted | Publish a payload to every subscriber of a topic as an async `(upd topic seq payload)`; returns the sequence number, or `0` when the topic has no subscribers (nothing is sent and the sequence does not advance) |
| `.mc.stats` | variadic (0) | — | Multicast counters as a dict: `topics`, `subscriptions`, `published`, `delivered`, `dropped`, `framed`, `tx_limit_bytes`, `tx_limit_frames`, `tx_hwm_bytes` |

`.mc.sub` and `.mc.unsub` act on the connection that sent the request, so they are called over IPC, from the client's side of an `.ipc.send`; called outside a connection they raise `domain`. A request that has closed its own connection has none to subscribe: `.mc.sub` raises `domain` there too, and `.mc.unsub` does nothing.

A subscriber receives each publication as an asynchronous call of a function it defines, named `upd`: `(upd topic seq payload)`, where `topic` is a string, `seq` an `i64` and `payload` the published value. Sequence numbers start at `1` for each topic and rise by one for every publication that had at least one subscriber, so a subscriber detects a gap by comparing `seq` with the previous value plus one. A topic whose last subscriber leaves is forgotten, so its numbering starts again at `1` with the next subscription.

```lisp
;; publisher process (port 5000)
(.mc.pub "depth" (table [px] (list [10 11])))   ;; => 0 while nobody subscribes

;; subscriber process
(set upd (fn [topic seq batch] (println topic seq (count batch))))
(set h (.ipc.open "localhost:5000"))
(.ipc.send h (list '.mc.sub "depth" null))      ;; => 1, the next sequence number
;; each later .mc.pub on the publisher now calls upd here
```

A publication is serialized once for each distinct compression policy among the subscribers, not once per subscriber. Each connection queues what its socket cannot take immediately, bounded by [`.ipc.txlimit`](#ipctxlimit): a subscriber whose backlog would exceed the limit is removed from the topic and its connection is closed, so a lagging consumer finds out instead of silently missing updates. A subscriber that has closed its side is removed too; messages it sent before that and the server has not read yet still run, then its connection ends. `.mc.stats` reports:

| Key | Meaning |
|---|---|
| `topics`, `subscriptions` | Topics with at least one subscriber, and subscriptions across all of them. |
| `published` | Publications that had at least one subscriber. |
| `delivered` | Frames successfully queued to a subscriber. |
| `dropped` | Subscribers removed because a send failed or the backlog limit was exceeded. |
| `framed` | Wire frames built: one per distinct compression policy per publication. |
| `tx_limit_bytes`, `tx_limit_frames` | The backlog policy in force. |
| `tx_hwm_bytes` | The largest backlog any connection has held. |

## Connection Hooks

The server side exposes the inbound connection lifecycle to Rayfall code through five user-installable lambdas under `.ipc.on.*` — `open`, `close`, `sync`, `async`, and `auth` — plus the `(.ipc.handle)` accessor that returns the current connection's handle inside any hook. `(.ipc.auto_journal_eval)` answers `true` while the current evaluation runs inside an auto-journaled request (a sync one, or an async one while the [posts switch](../namespaces/log.md#log-posts) is on), where the request is already the journal entry and handlers must not `.log.write` frames of their own. `close` also fires on the client side for a connection opened with `.ipc.open`, so a subscriber sees its publisher go away. See [IPC Connection Hooks](ipc-hooks.md) for the full reference: signatures, install / clear semantics, the reserved-namespace carve-out, per-hook error handling, and the restricted-mode interaction.

## Serialization with `ser`

The `ser` builtin converts any value to a binary buffer (a `U8` vector). Pass it any Rayforce value — atom, vector, list, or table:

```lisp
;; Serialize an integer
(ser 42)
;; => [0xfa 0xde 0xfa 0xce 0x03 0x00 0x00 0x00 ..]

;; Serialize a vector
(ser (til 10))

;; Serialize a string
(ser "hello")

;; Serialize a table
(set t (table [x y] (list [1 2 3] ['A 'B 'C])))
(ser t)
```

The result is always a `U8` byte vector containing the IPC header followed by the serialized payload.

A value nested deeper than 512 levels (a list inside a list, 513 times) is not serialized: `ser` fails with `limit`, because 512 is the nesting `de` reads. A server whose reply is such a value answers with that error, and the connection stays open.

The wire format writes a value out in full, so each repeat of a shared part is written again. A value may repeat shared parts up to 1 GiB of extra output: past that, `ser` fails with `limit` before writing anything, and a reply that is such a value is that error (see [Values that repeat their parts](../data-types/collections.md#values-that-repeat-their-parts)).

## Deserialization with `de`

The `de` builtin reconstructs a value from its binary representation. Compose it with `ser` for a perfect round-trip:

```lisp
;; Round-trip an integer
(de (ser 42))
;; => 42

;; Round-trip a vector
(de (ser (til 10)))
;; => [0 1 2 3 4 5 6 7 8 9]

;; Round-trip a string
(de (ser "hello"))
;; => "hello"

;; Round-trip a float
(de (ser 3.14))
;; => 3.14

;; Round-trip a boolean
(de (ser true))
;; => true

;; Round-trip a list of mixed types
(de (ser (list 1 "two" 3.0)))
;; => (1 "two" 3.0)

;; Round-trip a table
(set t (table [x y] (list [1 2 3] ['A 'B 'C])))
(de (ser t))
;; => the same 3-row table with columns x (i64) and y (sym)
```

### Functions { #functions }

A builtin goes over the wire as its registered name, and comes back as the
builtin registered under that name, whatever either side has since bound to
that name. Rebinding a name changes what the text means, not which builtin a
function value is. So after `(set sum max)` on the client, `(.ipc.send h (list
max [1 2 3]))` and `(.ipc.send h (list sum [1 2 3]))` both answer `3`, even on
a server that ran `(set max min)`, while the text request `"(max [1 2 3])"`
runs the server's `max`, `min`, and answers `1`. `de` works the same way
locally, and so does a [journal snapshot](../namespaces/log.md#log-snapshot):
after `(set sum max)` and `(set max min)`, a restart gives `(sum [1 2 3])` =
`3` and `(max [1 2 3])` = `1`. Restricted mode still applies to the builtin
that arrives: a restricted builtin sent as a function value to a `-U` server
is refused with `access`.

The wire format is unchanged: a builtin's bytes are its type, its name and a
terminating NUL, and an unaliased builtin is written exactly as before.

A function that is no builtin, such as a native an embedder made with
`ray_fn_unary`, `ray_fn_binary` or `ray_fn_vary`, goes by the name of a global
holding it, and a builtin's name never counts as one. The receiver resolves
that name among its own globals, so it must bind the same name. A native
bound at a dotted path under the name it carries, such as `ns.g`, goes by
that name. `ser` refuses, with a `domain` error that names the function, a
function that has no such name, whether alone or inside a list:

- a native bound to no global, or only to a local (a `let` or a lambda's
  parameter): only globals name a function on the wire, and a local of the
  same name never stands for it on either side;
- a native bound only to globals whose names hold a NUL byte (stored
  symbols from old data can), as the wire name ends at the first NUL;
- a native bound only under a builtin's name (`(set sum mine)` and nothing
  else). It used to be written as that builtin's name and decoded as the
  receiver's builtin;
- a function object the engine made for its own use, labelled as a builtin
  whose function it does not have, even when a global such as `mine` holds
  it.

To send such a native, bind it to a global whose name no builtin has, on both
sides, such as `(set mine f)`, or send the name as a symbol (`'mine`) and
resolve it on the receiver. A journal snapshot that holds such a native in a
global now fails to save, where it used to save a value that loaded as
something else.

Both ends need this release for the full guarantee. An older sender still
writes a builtin under the first global holding it, so after `(set sum max)`
it sends `max` as `sum`, and a new receiver then runs its `sum`. An older
receiver still resolves a builtin's name among its globals, so its own
rebinding of `max` still changes what a new sender's `max` runs. In a
mixed-version deployment, upgrade the senders and the receivers, or send
names as symbols and resolve them on the receiver until both are upgraded.

### A list holding an error value { #a-list-holding-an-error-value }

A list that holds an error value among its cells deserializes to its first
error, not to the list: `de` and an IPC reply give that error alone, with its
own code and message, and the other cells are lost. Journal replay does not
pass that error on: a frame whose payload is such a list stops the replay
there, after the entries before it have run, and
[`.log.replay`](../namespaces/log.md#log-replay) fails with `deser`
("deserialization failed at chunk N — framing intact, content/version
skew"), not with the cell's code or message (`RAY_JREPLAY_DESER` from
`ray_journal_replay` in C).

No Rayfall program builds such a list. A caught error is a dict,
`{code msg}` (`{code msg usage}` when it is about a builtin's call), and a
list of those round-trips whole:

```lisp
(type (try (+ 1 "a") (fn [e] e)))            ;; => 'DICT
(set L (list (try (+ 1 "a") (fn [e] e)) 3))
(de (ser L))                                 ;; => the same two-cell list
```

An error that is not caught cannot become a cell: `(list 1 (+ 1 "a"))`
raises the error instead of making a list. The case arises only for a list
built in C, or read from the wire, whose cells hold `RAY_ERROR` objects. One
is the reply to a request sent with `RAY_IPC_FLAG_VERBOSE`
(`[captured, result]`): when the result is an error, the client reads that
error, not the two cells. A C program that needs a list of errors to arrive
whole carries each one as its dict form (see the
[C API notes](../c-api/core.md#ray_err_code-ray_err_msg)).

## Wire Format

Every serialized payload begins with a 16-byte `ray_ipc_header_t` header, followed by the serialized object bytes. The header layout:

| Offset | Size | Field | Description |
|---|---|---|---|
| 0 | 4 bytes | `prefix` | Magic bytes `0xcefadefa` — identifies Rayforce binary data |
| 4 | 1 byte | `version` | Wire-format version (`RAY_SERDE_WIRE_VERSION`, currently `4`). Decoupled from `RAY_VERSION_MAJOR`. Readers accept version 3 for existing serialized objects and journals; live IPC peers still require an exact handshake match before exchanging frames. |
| 5 | 1 byte | `flags` | Bit 0 (`0x01`): compressed (0 = no, 1 = yes). Bit 1 (`0x02`, `RAY_IPC_FLAG_RESTRICTED`): journal-only — records that a persisted frame arrived on a `-U` restricted connection so replay re-imposes the restriction; ignored on the live wire. Bit 2 (`0x04`, `RAY_IPC_FLAG_VERBOSE`): request that the server capture the eval's stdout/stderr and return `[captured_str, result]` (used by the remote-REPL wrapper). Bit 3 (`0x08`, `RAY_IPC_FLAG_CANCEL_SEEN`): on a reply over a shared-memory or RDMA connection, the server has taken a cancel byte since its last reply (see the transports above). |
| 6 | 1 byte | `endian` | Endianness: `0` = little-endian |
| 7 | 1 byte | `msgtype` | Message type: `0` = async, `1` = sync, `2` = response, `3` = upgrade (a transport record, never evaluated or journaled; see [Transports](#transports)) |
| 8 | 8 bytes | `size` | Payload size in bytes (`int64`) |

The corresponding C struct:

```c
typedef struct ray_ipc_header_t {
    uint32_t prefix;     /* RAY_SERDE_PREFIX (0xcefadefa) */
    uint8_t  version;    /* RAY_SERDE_WIRE_VERSION (currently 4) */
    uint8_t  flags;      /* bit0 compressed, bit1 restricted (journal), bit2 verbose */
    uint8_t  endian;     /* 0 = little-endian */
    uint8_t  msgtype;    /* 0 = async, 1 = sync, 2 = response, 3 = upgrade */
    int64_t  size;       /* payload size in bytes */
} ray_ipc_header_t;
```

The header is exactly 16 bytes, enforced by a compile-time static assertion.

Version 4 extends an error payload from its eight-byte category field to
`category[8]`, a one-byte message length, and up to 255 message bytes: the
error's own message, the text it was raised with. Version
3 error records remain readable as category-only errors so persisted objects
and journals survive the upgrade.

### Errors with the server's frames { #errors-with-the-servers-frames }

An error a server answers with may carry its frames, where it was raised
there (the frames `try` hands a handler as `trace`). Only a server that
agreed `RAY_IPC_CAP_ETRACE` with the client writes them, and only in a
reply: `ser`, saved objects, `.qdb` snapshots and the journal never do. The
record follows the message. Byte 7 of the category field, zero otherwise,
is `0x01`, and then come a one-byte count of entries (1 to 18) and the
entries, each a kind byte followed by its fields, in the frame's byte order:

| Kind | Fields | The entry |
|---|---|---|
| `0` | `file_len` (2 bytes, at most 4096), `file`, `line` (4), `col` (4) | a frame, `{file line col}` |
| `1` | `n` (4) | `{more: n}`, the frames past the first 16 |
| `2` | `n` (4) | `{hidden: n}`, server-side frames a restricted server leaves out |

The client checks the whole record against these bounds and the bytes it
has before it reads or allocates anything; a record that breaks one is a
`domain` error in place of the reply.

A server started with `-U` keeps only the frames that lie in the
request's own text, the text the client sent, and puts one `{hidden: n}`
in place of all the others, so no file name, line or function of its own
code reaches the client. A frame is the request's own when it was
recorded from the text object the server made when it parsed the
request: server-side text that merely equals the request, or has the
same name (`repl`), stays hidden, so the rule cannot be used to test a
guess of a server file's text. A request sent as a parsed expression
rather than text has no text of its own: all its frames are hidden.

A file name a server sends, like the message of its error, is shown
escaped in the REPL's error line and its `on server:` lines: control
bytes, C1 controls and bytes that are not UTF-8 are written `\033`,
`\r`, `\302\233` and the like (see [Text from elsewhere in an error
line](../guides/errors.md#text-from-elsewhere-in-an-error-line)), and a
printed `remote` escapes them as any string inside a list is. A server
cannot put terminal control sequences on the client's screen through
them.

A server started with `-u` (a password only) is not restricted and sends every
frame, its file names as they were given.

The compatibility is one way. Journals, `.qdb` snapshots and serialized
objects written by a version 4 binary cannot be read by a version 3 binary,
and v3 and v4 peers refuse each other at the handshake. A v3 client
connecting to a v4 server reports `wire version mismatch`, and the server
logs both versions; a v4 client connecting to a v3 server sees the
connection reset.

**Upgrading from v3.** Upgrade all peers together:

- Stop every process that talks to another, upgrade them all, then start
  them again. A v3 and a v4 process cannot be connected.
- Do not run a version 3 binary on a journal or snapshot that a version 4
  binary has written. To keep a way back, archive the v3 files before the
  first start of v4.
- A version 3 binary that opens a version 4 journal reports a bad tail and
  suggests truncating it. Do not truncate it: the log is valid, and the
  truncation would delete its records.

A receiver admits a positive wire body of at most 256 MiB. The decoded
serialized body is also limited to 256 MiB: compression does not raise this
limit. An oversized response is replaced with an `io` error rather than a
frame the peer will reject.

Queued outgoing messages have a separate 256 MiB **complete-frame** cap,
including the 16-byte header. Thus a plain queued body is at most 268435440
bytes; a compression-eligible decoded body up to 256 MiB may still fit after
compression. Known-uncompressed and decoded-size refusals occur before
payload allocation. These per-message limits are not a process-memory budget.


### Wire-version history

- **v2** — atoms serialized as `type(1) + value-bytes`. Typed-null atoms (`0Nl`, `0Nf`, …) lost their null bit on round-trip.
- **v3** — atoms serialized as `type(1) + flags(1) + value-bytes`. Bit 0 of `flags` carries the typed-null marker; `(de (ser 0Nl))` now returns `0Nl`. The [handshake byte](#handshake) advertises the same version so peers speaking different wire versions are closed before any payload is exchanged.
- **v4** (current) — error records carry `category[8]`, a one-byte message length and up to 255 message bytes, so an error sent over IPC or written to a journal keeps its message. Each record carries its own error's message, so a list of several errors writes each one's text. v4 reads v3 objects and journals; live peers must both be v4.

Because the version field is checked symmetrically on send and receive, a v3 peer will refuse to connect to a v2 peer (and vice versa) rather than silently mis-parsing.

## Compression

Payloads larger than 2,000 bytes are automatically compressed using delta + RLE encoding. This works especially well for sorted columnar data (long runs of identical delta bytes).

- **Delta encoding** — each byte is replaced by the difference from the previous byte
- **RLE** — runs of identical bytes are stored as (count, value) pairs
- **Threshold** — payloads ≤ 2,000 bytes are sent uncompressed
- **Transparent** — compression is automatic; the `flags` header byte signals whether the payload is compressed

If compression doesn't reduce the payload size, the data is sent uncompressed. Links that never leave the host — loopback and Unix-domain peers, and any connection that moved to shared memory or RDMA — do not compress unless `.ipc.open` set a threshold explicitly; see [Transports](#transports).

## Supported Types

All core Rayforce types serialize and deserialize faithfully:

| Category | Types |
|---|---|
| Integer atoms | `i64`, `bool` |
| Float atoms | `f64` |
| String atoms | `str`, `sym` |
| Temporal atoms | `date`, `time`, `timestamp` |
| Other atoms | `guid`, `null` |
| Vectors | All typed vectors (`I64`, `F64`, `BOOL`, `STR`, `SYM`, `DATE`, `TIME`, `TS`, `GUID`), including sentinel null state |
| Collections | `list` (heterogeneous, nested), `dict` |
| Tables | `table` (column names + column vectors) |

## C API

The serialization functions are declared in `src/store/serde.h`:

| Function | Description |
|---|---|
| `ray_ser(obj)` | Serialize `obj` to a `U8` vector with IPC header |
| `ray_de(bytes)` | Deserialize from a `U8` vector, validates IPC header |
| `ray_serde_size(obj)` | Calculate serialized size (excluding header) |
| `ray_ser_raw(buf, obj)` | Serialize into a caller-provided buffer (no header) |
| `ray_de_raw(buf, len)` | Deserialize from raw buffer, updates `len` with bytes consumed |

## Use Cases

- **Remote queries** — run analytics on a server-side dataset from a client REPL
- **Multi-process architecture** — one server process owns the data, multiple clients query it
- **In-memory data exchange** — `ser` / `de` round-trip any Rayforce value through a compact byte vector
- **Table persistence** — for saving tables to disk, use splayed/partitioned storage (see [Storage Guide](../guides/storage.md))

## Limitations

- **No streaming** — the entire object is serialized at once; there is no chunked or incremental mode
- **Nesting depth** — a value nested deeper than 512 levels cannot be sent or received (`limit` when sending, `domain` when reading one)
- **Repeated parts** — a value whose repeated shared parts would add more than 1 GiB of output cannot be sent (`limit`)
- **Error cells** — a list built in C whose cells hold error objects reads back as its first error, not as the list, and stops a journal replay with `deser` (see [A list holding an error value](#a-list-holding-an-error-value)); a caught error, a dict, round-trips
- **Single-threaded server** — the server processes queries sequentially on the main thread. Long-running queries block other clients.
- **Plaintext transport** — data travels unencrypted over TCP. Use on trusted networks or tunnel through SSH for security.
- **Shared secret only** — authentication uses a single password for all clients (`-u`/`-U`). There is no per-user access control.
