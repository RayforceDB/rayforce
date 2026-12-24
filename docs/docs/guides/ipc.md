# IPC Guide

Rayforce includes a built-in IPC layer that turns any Rayforce process into a query server. Clients connect over TCP, send queries or data, and receive serialized results back. This guide walks through the full workflow from starting a server to building multi-process architectures.

## 1. Getting Started

The fastest way to try IPC: start a server in one terminal and connect from another.

### Start a Server

The `-p` flag starts Rayforce in server mode, listening on the given port:

```bash
./rayforce -p 5000
```

The server starts, prints a listening message, and waits for connections. It also runs a REPL, so you can interact with it directly.

`-p 127.0.0.1:5000` listens on one address only, `-p [::1]:5000` on an IPv6 one. `-p 0` takes a free port from the kernel and names it on stderr, `listening on *:41234`; from Rayfall, `(.sys.listeners)` reads it back.

### Connect from a Client

In a second terminal, start a regular Rayforce REPL and open a connection:

```text
;; Open a handle to the server
(set h (.ipc.open "127.0.0.1:5000"))
```

The `.ipc.open` function returns a connection handle. Use `.ipc.send` to send a query string to the server, which parses, evaluates, and returns the result:

```text
;; Send a query, get the result back
(.ipc.send h "(+ 1 2)")
;; => 3
```

When you are done, close the connection:

```text
(.ipc.close h)
```

## 2. Loading Data on the Server

A server is most useful when it holds data that clients query remotely. Use an init script to load data at startup.

### Start with an Init Script

```bash
./rayforce -p 5000 init.rfl
```

The server executes `init.rfl` before accepting connections. A typical init script creates tables:

```lisp
;; init.rfl — load data into the server
(set trades (table [sym price qty time]
  (list [AAPL GOOG AAPL MSFT GOOG]
        [150.5 2800.0 151.2 310.0 2795.0]
        [100 50 200 75 120]
        [09:30:00 09:30:01 09:30:05 09:30:10 09:30:12])))

(set quotes (table [sym bid ask]
  (list [AAPL GOOG MSFT]
        [150.0 2790.0 309.5]
        [150.5 2800.0 310.5])))

(println "Loaded trades and quotes")
```

### Query from a Client

Once the server has data, clients can query it remotely:

```text
(set h (.ipc.open "127.0.0.1:5000"))

;; Query the remote trades table
(.ipc.send h "trades")
;; => the full trades table is returned

;; Run a filtered query
(.ipc.send h "(select {from: trades where: (== sym 'AAPL)})")

(.ipc.close h)
```

## 3. Remote Queries

The server evaluates any valid Rayfall expression sent as a string. This means you can run filters, aggregations, joins, and any other operation remotely.

### Filtered Queries

```text
;; All trades where price exceeds 100
(.ipc.send h "(select {from: trades where: (> price 100)})")
```

### Aggregations

```text
;; Total quantity traded
(.ipc.send h "(select {from: trades total: (sum qty)})")

;; Volume-weighted average price by symbol
(.ipc.send h "(select {from: trades by: sym vwap: (/ (sum (* price qty)) (sum qty))})")
```

### Joins

```text
;; Join trades with quotes on sym
(.ipc.send h "(select {from: (left-join [sym] trades quotes)})")
```

!!! note "Tip"

    The query string is parsed and evaluated entirely on the server. Only the final result is serialized and sent back to the client. This means large intermediate results never cross the network.

## 4. Dynamic Queries & Expression Payloads

`.ipc.send` accepts any serializable value, not just strings. The server behavior depends on what you send:

| Payload type | Server behavior |
|---|---|
| String | Parsed as Rayfall code and evaluated |
| List with function head | Evaluated as a function call — no parsing needed |
| Data (vector, table, atom) | Evaluated as identity — returned as-is |

### Expression payloads

Instead of strings, construct the query as a list. Builtins resolve to function objects — use them directly as the list head. Dict literals are self-evaluating, so column references inside them are preserved for server-side resolution:

```text
;; Arithmetic
(.ipc.send h (list + 1 2))
;; => 3

;; Select with filter — dict is self-evaluating, select resolves columns
(.ipc.send h (list select {from: trades where: (> price 200)}))
;; => filtered trades table

;; Aggregation by group
(.ipc.send h (list select {from: trades by: sym total: (sum qty)}))

;; Map a lambda over server-side data
(.ipc.send h (list map (fn [x] (* x 2)) (list til 10)))
;; => [0 2 4 6 8 10 12 14 16 18]
```

For dynamic queries, substitute runtime values into the expression:

```text
;; Dynamic filter threshold
(set threshold 200)
(.ipc.send h (list select {from: trades where: (list > (quote price) threshold)}))

;; Dynamic grouping
(set group-col 'sym)
(.ipc.send h (list select {from: trades by: group-col total: (list sum (quote qty))}))
```

!!! note "How it works"

    Dict literals are self-evaluating — `{from: trades where: (> price 200)}` preserves its contents as data. When the server evaluates the list, `select` resolves `trades` and `price` in the table context. Use `(list ...)` inside the dict when you need to splice runtime values into an expression.

    Because the query is built as data, `(quote price)` and `(quote qty)` evaluate to the literal symbols `'price` and `'qty` as each `(list ...)` is constructed. A literal symbol that names a from-table column resolves to that column during query evaluation, so they resolve to the `price` and `qty` columns. The tick forms `'price`/`'qty`, and bare `price`/`qty`, work the same way.

## 5. Async Fire-and-Forget

`.ipc.send` blocks until the server replies. When you don't need a reply — firing a write, pushing an update, kicking off background work — use `.ipc.post` instead. It returns once the message is written, without waiting for the server to evaluate it. Writing can still wait: when the server is not reading and the connection's buffer is full, `.ipc.post` blocks until the server makes room (see the [`.ipc.post` reference](../namespaces/ipc.md#ipc-post)).

```text
(set h (.ipc.open "127.0.0.1:5000"))

;; Fire-and-forget: returns the null object once the message is written
(.ipc.post h "(set last-update 42)")

(.ipc.close h)
```

On the server, async messages are handled by the `.ipc.on.async` hook (or, with no hook installed, evaluated like any other message). No result is sent back, so a server-side error is logged on the server and never reaches the sender. `.ipc.post` only reports **local** failures: a `type` error if the handle isn't an integer or the message isn't serialisable, or an `io` error if the connection is closed.

Messages on a single connection are processed in send order, so a `.ipc.post` followed by a `.ipc.send` on the same handle will have been applied on the server by the time the synchronous reply comes back.

Use `.ipc.send` when you need the result or need to know the server succeeded; use `.ipc.post` when throughput matters and the send is one-way. See the [`.ipc.post` reference](../namespaces/ipc.md#ipc-post) for the full signature and error semantics.

## 6. Authentication

Rayforce supports password-based authentication with an optional read-only restriction.

### Password Authentication

Start the server with `-u` to require a password from all clients:

```bash
./rayforce -p 5000 -u secretpass
```

Clients must supply the password when connecting:

```text
(set h (.ipc.open "127.0.0.1:5000:user:secretpass"))
```

The connection string format is `host:port:user:password`. The username is transmitted but not validated on the server — only the password is checked. The user ends at its `:` and cannot contain one; the password is everything after it, `:` included, so `"127.0.0.1:5000:admin:p:w"` sends the password `p:w`. Any other punctuation (`@`, `!`) stays as written in either. Each of the user and the password is at most 127 bytes in `.ipc.open`, and the two together, as `user:password`, at most 254 bytes (so a 127-byte user with a 127-byte password is refused: `credentials too long`); a server's password is at most 253 bytes (`-u` and `-U` refuse a longer one at startup), the most the handshake carries.

### Read-Only Mode

Use `-U` instead of `-u` to enable authentication with read-only restrictions:

```bash
./rayforce -p 5000 -U secretpass
```

In read-only mode, clients can run queries and read data, but mutating operations (`set`, a top-level `let`, an `update`, `delete`, `insert` or `upsert` on a named table such as `from: 't`, file writes, system commands) are blocked; a `let` inside the request's own lambda or `do` still binds a local, and the same four forms on a table value (`from: t`) answer a new table and bind nothing (see [restricted mode](../storage/ipc.md#-u-password-restricted-mode)). The server returns an error if a restricted builtin is called.

The rule covers the server's own functions too. A read verb that needs a restricted builtin itself, such as one that asks another process for its half over `.ipc.send`, can be marked with [`.sys.trust`](../namespaces/sys.md#sys-trust) in the server's boot script. A client calling it runs its body unrestricted, isolated from the client's own bindings, while everything else the client sends stays read-only:

```lisp
;; boot script of the -U server
(set peer (.ipc.open "127.0.0.1:5001"))
(set peer_count (fn [] (.ipc.send peer "(count (til 3))")))
(.sys.trust 'peer_count)
```

```lisp
;; a client of that server
(.ipc.send h "(peer_count)")                 ;; => 3
(.ipc.send h "(.ipc.send peer \"(+ 1 2)\")")   ;; => error: access
```

A trusted verb must treat its arguments as data: a function it is passed and calls, or an expression it evaluates, runs unrestricted too.

!!! note "Reference"

    See the [IPC & Serialization](../storage/ipc.md) reference page for the full list of restricted builtins in read-only mode.

## 7. Multi-Process Architecture

A common pattern is one data server with multiple query clients. Each client connects independently and runs queries against the shared data.

### Example: Trade Analytics System

**Terminal 1 — Data server:**

```bash
# Start the server with trade data
./rayforce -p 5000 init.rfl
# Server output: "Loaded trades and quotes"
# Server is now listening on port 5000
```

**Terminal 2 — Analytics client:**

```text
./rayforce

;; Connect to the data server
(set h (.ipc.open "127.0.0.1:5000"))

;; Run aggregations
(.ipc.send h "(select {from: trades by: sym avg_price: (avg price) total_qty: (sum qty)})")

;; Find the most active symbol
(.ipc.send h "(select {from: trades by: sym n: (count) desc: 'n take: 1})")
```

**Terminal 3 — Monitoring client:**

```text
./rayforce

(set h (.ipc.open "127.0.0.1:5000"))

;; Check current row count
(.ipc.send h "(count trades)")
;; => 5

;; Check table schema
(.ipc.send h "(meta trades)")
```

!!! note "Note"

    The server is single-threaded: it runs one message at a time, each connection's in the order they were sent. Connections take turns: after 64 messages from one, the others are looked at before its next. New connections, timers, and the open and close hooks of other connections can therefore run between one connection's messages. A message that ends the server (`(exit 0)`) or closes another connection can likewise run while messages sent earlier on that other connection still wait; those are then not run. For CPU-intensive workloads, consider partitioning data across multiple server processes.

## 7a. Fast Transports

Two Rayforce processes that can do better than TCP do so on their own. After the handshake a connection between them moves to shared-memory rings when both are on one host, and to RDMA when they are on different hosts that both have a device; a connection to or from an older build, or across hosts without devices, stays on TCP. Nothing in a script changes: `.ipc.send`, `.ipc.post`, hooks, journaling and restricted mode behave the same on every transport, and so do messages the two sides exchange while the connection moves — a greeting posted from `.ipc.on.open`, the posts an `.ipc.on.async` hook makes in reply. A server shares at most 2 GB of rings at once (63 connections) and holds at most 2 GB of RDMA endpoints (16 connections); further connections stay on TCP.

```lisp
;; On the server's host
(set h (.ipc.open "127.0.0.1:5000"))
(get (.ipc.handle h) 'transport)
;; => shm

;; From another host on the same InfiniBand or RoCE fabric
(set h (.ipc.open "10.99.0.2:5000"))
(get (.ipc.handle h) 'transport)
;; => rdma

;; Keep one connection on TCP, or insist on a transport (an `io` error
;; when it cannot be had)
(.ipc.open "127.0.0.1:5000" (dict ['transport] ['tcp]))
(.ipc.open "10.99.0.2:5000" (dict ['transport] ['rdma]))

;; A server that must not share memory with anyone
(.ipc.transport 'tcp)
```

See [Transports](../storage/ipc.md#transports) for how the switch works, what it measured, and [`.ipc.transport`](../namespaces/ipc.md#ipc-transport) for the policy.

## 8. Error Handling

Several categories of errors can occur during IPC operations.

### Connection Refused

If the server is not running or the port is wrong, `.ipc.open` returns an error:

```text
(.ipc.open "127.0.0.1:9999")
;; => error: io: connection refused: 127.0.0.1:9999
```

Each other way a connect can fail has its own message: `connection timed out` (no answer within the timeout, the answer to a login included), `wire version mismatch`, `handshake failed: the server closed the connection` (it closed before the handshake finished) or `handshake failed: unexpected reply`, `transport ... unavailable`, `connect failed: <reason>` for any other socket error, and, in a program that embeds Rayforce and has not attached an event loop, `no event loop to connect to HOST:PORT from: attach a poll with ray_poll_create and ray_runtime_set_poll before connecting` (see [C API](#9-c-api)).

### Authentication Errors

Connecting without credentials to a password-protected server, or supplying the wrong password:

```text
;; No credentials — server requires auth
(.ipc.open "127.0.0.1:5000")
;; => error: access: server requires authentication

;; Wrong password
(.ipc.open "127.0.0.1:5000:user:wrongpass")
;; => error: access: authentication failed
```

### Read-Only Restriction

When connected to a `-U` server, mutating operations are rejected:

```text
;; Trying to set a variable on a read-only server
(.ipc.send h "(set x 42)")
;; => error: restricted in read-only mode
```

### Network Errors

If the server shuts down or the network drops while a query is in flight, `.ipc.send` returns an error. Use `try` to handle errors gracefully:

```text
(try
  (println "Trade count:" (.ipc.send h "(count trades)"))
  (fn [e] (println "Query failed:" e)))
```

## 9. C API

The IPC layer is also accessible from C, enabling you to embed Rayforce clients in applications.

### Functions

| Function | Description |
|---|---|
| `ray_ipc_connect(host, port, user, password, timeout_ms)` | Open a connection. Returns a handle, or a negative code: `RAY_IPC_ERR_REFUSED` (-1) to `RAY_IPC_ERR_UPGRADE` (-12), listed next to its declaration in `rayforce.h`. Needs a poll attached to the runtime (`ray_poll_create`, `ray_runtime_set_poll`): without one it returns `RAY_IPC_ERR_NO_POLL` (-8) before opening a socket. Pass `NULL` for user/password if no auth, and `0` for `timeout_ms` to use the default connect timeout. The connection moves to shared memory or RDMA under the process policy, as `.ipc.open` does. |
| `ray_ipc_connect_with(host, port, user, password, &opts)` | The same with every `.ipc.open` option in a `ray_ipc_open_opts_t`: `timeout_ms`, `compress_threshold` (`RAY_IPC_COMPRESS_AUTO`, `RAY_IPC_COMPRESS_NEVER`, or bytes), `keepalive_ms` (`RAY_IPC_KEEPALIVE_AUTO`, `RAY_IPC_KEEPALIVE_OFF`, or a budget in ms) and `transport` (`RAY_IPC_XPORT_AUTO`, `_TCP`, `_SHM`, `_RDMA`). Start from `RAY_IPC_OPEN_OPTS_DEFAULT`: a zeroed struct compresses every frame. `NULL` opts take the defaults. Returns `RAY_IPC_ERR_TRANSPORT` (-7) when the transport asked for cannot be taken. See [the C API reference](../c-api/core.md#ray_ipc_connect_with). |
| `ray_ipc_xport_policy_set(policy)` / `ray_ipc_xport_policy_get()` | The process transport policy behind `.ipc.transport`. |
| `ray_ipc_send(handle, msg)` | Synchronous send: serialize `msg`, send, wait for response, return deserialized result. |
| `ray_ipc_send_async(handle, msg)` | Fire-and-forget send: serialize and send `msg` without waiting for a response. |
| `ray_ipc_close(handle)` | Close the connection and free the handle. |
| `ray_ipc_tx_info(handle, &info)` | Fill a `ray_ipc_tx_info_t` for a live connection, or answer `RAY_ERR_IO` for a handle that holds none: its transmit limits and backlog, `inbound`, `transport` and `opened_ns` (when it was accepted or opened). |
| `ray_ipc_handle_serial(handle)` | The serial of the connection at `handle`, or 0 when it holds none. The serial is the connection's identity: never 0, the same for its whole life, and never given to another connection in the process. |
| `ray_ipc_close_serial(handle, serial)` | Close the connection at `handle` only if its serial is still `serial`; otherwise, or for a `serial` of 0, do nothing. |
| `ray_poll_set_restricted(poll, restricted)` | Make connections created afterward evaluate in restricted (read-only) mode. Call before servicing an embedded listener. |
| `ray_ipc_listen_at(poll, host, port)` | Listen on the given poll loop, on one IPv4 or IPv6 address (`NULL`: every IPv4 interface; an IPv6 address listens on IPv6 only). Port 0 takes a free port. Returns the listener id, or -1 with `errno` set. Used by `-p` mode. |
| `ray_poll_listener_port(poll, id)` | The port a listener is bound to (the kernel's, for port 0), or -1 for an id that is not a TCP listener. A listener is one `ray_ipc_listen_at` opened (as `-p` and `.sys.listen` do); `rayforce.h` has no call that registers a socket of another wire protocol as one. |
| `ray_poll_listener_close(poll, id)` | Stop listening; the connections the listener accepted stay open. |
| `ray_poll_listener_auth_set(poll, id, password, restricted)` | Give one listener its own password (`NULL` or empty: none) and role, in place of the poll's. Returns `RAY_OK`; `RAY_ERR_LIMIT` for a password past `RAY_POLL_PASSWORD_MAX` (set anyway, so the listener refuses every login); `RAY_ERR_OOM` (the listener then refuses every login); `RAY_ERR_DOMAIN` for an id that is not a listener of poll. |
| `ray_poll_listener_auth_required(poll, id)` / `ray_poll_listener_auth_check(poll, id, creds, len)` / `ray_poll_listener_restricted(poll, id)` | The listener's own setting, else the poll's, for an embedder wire that passes an id these calls recognize (one `ray_ipc_listen_at` returned and not yet closed). An id that is not a listener of poll fails closed: a login is required, none matches, and the role is restricted. |

The connection inspection and identity helpers (`ray_ipc_tx_info`, `ray_ipc_handle_serial`, and `ray_ipc_close_serial`) require the internal header `src/core/ipc.h`. They are not declared in the public `rayforce.h`.

A handle is a slot number: once a connection closes, the next connection opened or accepted can take the same handle. That includes a close done by the poll loop when the peer hangs up. A program that keeps a handle for later keeps its serial too, read with `ray_ipc_handle_serial` right after the open. Before it sends on the handle, it checks that the serial is still the one there, and it closes with `ray_ipc_close_serial`. Do not use `opened_ns` from `ray_ipc_tx_info` for this check: it is wall-clock time, and two connections opened within one tick of a coarse clock share it.

```c
uint64_t serial = ray_ipc_handle_serial(h);
/* ... later ... */
if (serial && ray_ipc_handle_serial(h) == serial)
    ray_ipc_send_async(h, msg);   /* still our connection */
ray_ipc_close_serial(h, serial);  /* closes only our connection */
```

An embedded read-only server can use only the public, pointer-based API:

```c
ray_poll_t* poll = ray_poll_create();
ray_poll_set_restricted(poll, true);
ray_runtime_set_poll(poll);

ray_t* listener = ray_eval_str("(.sys.listen 7701)");
/* Check listener for an error, then service IPC from the host loop. */
ray_poll_run_for(poll, 200);
ray_release(listener);
```

In a call with a timeout above zero a connection gets one turn of 64 messages
(two are possible on shared memory); what it has left waits for the next call.
With zero, each connection with input is read until it is found empty once. On
shared memory, the close hook of a peer that left more than a turn's messages and
went can run in the next call.

The restriction applies to connections created after the setter call;
existing connections keep their original evaluation mode.

### Per-listener password and role

One poll can serve a read-only port with one password and a read-write port
with another. A listener with no setting of its own uses the poll's
(`ray_poll_auth_set`, `ray_poll_set_restricted`); outbound connections
(`.ipc.open`, `ray_ipc_connect`) keep the poll's role and never take a
listener's. A listener here is one `ray_ipc_listen_at` opened (as `-p` and
`.sys.listen` do). The public header has no call that registers a socket of an
embedder's own wire protocol as a listener; a socket registered through
internal headers is one only if it carries the mark `ray_ipc_listen_at` sets.

```c
int64_t ro = ray_ipc_listen_at(poll, "127.0.0.1", 7701);
int64_t rw = ray_ipc_listen_at(poll, "127.0.0.1", 7702);
if (ray_poll_listener_auth_set(poll, ro, reader_password, true) != RAY_OK ||
    ray_poll_listener_auth_set(poll, rw, writer_password, false) != RAY_OK)
    /* refuse to start */;
```

The setting belongs to the listener: closing it drops the setting (its password
is wiped once no login still pending on that listener needs it), and a later
listener that reuses the id starts with none of its own. A connection is held to
what was in force when it was accepted: setting a new password or role, or
closing the listener, leaves connections already accepted (and logins still
pending) as they were. An embedder wire that applies a listener's setting
passes an id these calls recognize (one `ray_ipc_listen_at` returned and not
yet closed; any other id fails closed). It reads
`ray_poll_listener_auth_required` and `ray_poll_listener_restricted` when it
accepts, and checks the login with `ray_poll_listener_auth_check` while the
listener still exists. Every call is
made on the thread that owns the poll.

### Example: C Client

A connection lives in the runtime's event loop (its poll): create one and
attach it before connecting, and detach and destroy it after the last
handle is closed.

```c
#include <stdio.h>
#include <rayforce.h>

int main(int argc, char** argv) {
    ray_runtime_t* rt = ray_runtime_create(argc, argv);
    if (!rt) return 1;
    ray_poll_t* poll = ray_poll_create();
    ray_runtime_set_poll(poll);

    // Connect to a running server (returns a handle, or a negative
    // RAY_IPC_ERR_* code: see rayforce.h)
    int64_t h = ray_ipc_connect("127.0.0.1", 5000, NULL, NULL, 0);
    if (h < 0) {
        printf("Connection failed: code %lld\n", (long long)h);
        ray_runtime_set_poll(NULL);
        ray_poll_destroy(poll);
        ray_runtime_destroy(rt);
        return 1;
    }

    // Send a query string
    ray_t* query = ray_str("(+ 1 2)", 7);
    ray_t* result = ray_ipc_send(h, query);
    ray_release(query);

    if (RAY_IS_ERR(result)) {
        printf("Error: %s\n", ray_err_code(result));
        ray_error_free(result);
    } else {
        if (result->type == -RAY_I64) printf("Result: %lld\n", (long long)result->i64);
        ray_release(result);
    }

    ray_ipc_close(h);
    ray_runtime_set_poll(NULL);
    ray_poll_destroy(poll);
    ray_runtime_destroy(rt);
    return 0;
}
```

!!! note "Async sends"

    Async sends are useful for logging or fire-and-forget inserts where you do not need the server's response. Use `ray_ipc_send_async` to avoid blocking on the round-trip.

## Next Steps

- [**IPC & Serialization Reference**](../storage/ipc.md) — Wire format specification and full API details
- [**Storage Guide**](storage.md) — Persisting data with CSV, columnar files, and partitioned tables
- [**Core C API**](../c-api/core.md) — Working with `ray_t` objects, vectors, and tables in C
- [**Getting Started Tutorial**](../getting-started/tutorial.md) — Hands-on introduction to Rayfall
