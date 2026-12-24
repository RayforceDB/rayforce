# `.ipc.*` — connection IPC

Connect to a Rayforce server (`./rayforce -p <port>`) and exchange messages. A connection opens over TCP; between two Rayforce processes it then moves to a faster transport when both sides can — shared-memory rings on one host, RDMA across hosts — and stays on TCP otherwise (see [Transports](../storage/ipc.md#transports)). The wire format is the same compact binary serialisation used for `ser`/`de`, with automatic delta+RLE compression for payloads larger than 2,000 bytes on TCP links that leave the host. The connection builtins live here; the server-side connection hooks (`.ipc.on.open` / `.on.close` / `.on.sync` / `.on.async` / `.on.auth`) live on the [IPC Connection Hooks](../storage/ipc-hooks.md) page — they are user-settable lambda slots, not registered builtins, so they don't appear in the reference table below.

!!! note "One handle namespace"
    A handle is a handle, whichever side of the wire you are on: the `i64` returned by `.ipc.open` and the `h` a server-side hook receives (or reads via `.ipc.handle`) name connections in the same namespace, and `.ipc.send`, `.ipc.post`, and `.ipc.close` accept either. A server can therefore push messages back through the handle its hooks were given — from inside the hook or any time later. Handles are only meaningful inside the process that owns the connection; they are not stable identifiers across processes or reconnects.

!!! note "Restricted under `-U`"
    `.ipc.open`, `.ipc.close`, `.ipc.send`, and `.ipc.post` are `RAY_FN_RESTRICTED` — IPC chaining is blocked on a `-U` server (a peer cannot dial outward to a third server). `.ipc.handle` and `.ipc.handles` are always available: hooks read the current connection ID, and a client of a `-U` server can list its connections.

## Reference

| Function | Arity | Flags | Description |
|---|---|---|---|
| [`.ipc.open`](#ipc-open) | variadic | restricted | Open a connection to host:port (optional connect timeout in ms, or an options dict with `timeout`, `compress`, `keepalive`, `transport`), returns handle |
| [`.ipc.send`](#ipc-send) | variadic | restricted | Send a value over an IPC handle (sync request); optional third argument is a deadline in ms |
| [`.ipc.post`](#ipc-post) | binary | restricted | Send a message asynchronously (fire-and-forget); return the null object |
| [`.ipc.close`](#ipc-close) | unary | restricted | Close an IPC connection handle |
| [`.ipc.handle`](#ipc-handle) | variadic | — | Current connection handle inside any `.ipc.on.*` hook, `-1` outside |
| [`.ipc.handles`](#ipc-handles) | variadic | — | Every open IPC connection of this process as a table, one row per connection in handle order: the columns of `(.ipc.handle h)` and `opened`, when it was accepted or opened. Allowed under `-U` |
| [`.ipc.transport`](#ipc-transport) | variadic | restricted | Read or set the transport policy, `'auto`, `'tcp`, `'shm` or `'rdma`: what this process offers as a server and asks for as a client |
| [`.ipc.rxtime`](#ipc-rxtime) | variadic | restricted | Read or set receive timing (Linux, plain TCP, off by default): inbound requests carry the kernel's receive time of their final byte, read by `.ipc.arrived` and `.sys.querylog.timing`; returns the setting in force |
| [`.ipc.arrived`](#ipc-arrived) | variadic | — | When the IPC request being served arrived, as a timestamp (the kernel's receive time of its final byte, with `.ipc.rxtime` on); null outside a request or when not known |

## `.ipc.open` { #ipc-open }

Signature: `(.ipc.open "host:port")` or `(.ipc.open "host:port:user:password")`, with an optional second argument: a connect timeout in milliseconds, `(.ipc.open "host:port" 2000)`, or an options dict, `(.ipc.open "host:port" (dict [timeout keepalive] [2000 30000]))`.

An IPv6 address is written in brackets: `"[::1]:5000"`, `"[::1]:5000:user:password"`. A host name is resolved to IPv6 and IPv4 addresses alike.

In `host:port:user:password` the user ends at its `:` and holds none; the password is the rest of the string, `:` included (`"h:5000:u:p:w"` sends `p:w`), and other punctuation stays as written. Each is at most 127 bytes, and `user:password` together at most 254 bytes, the most the handshake carries (a 127-byte user with a 127-byte password is a `domain` error, `credentials too long`).

Returns: an `i64` handle. Negative handles never escape — errors are surfaced as Rayfall error objects:

- `type` — address argument is not a string, or the timeout argument is not an integer.
- `rank` — called with fewer than 1 or more than 2 arguments.
- `domain` — malformed address (missing port, port out of `(0, 65535]`, oversized host/user/password), a negative timeout, an unknown option key, or an out-of-range option value.
- `access` — server requires auth and you didn't supply credentials, **or** the server rejected the password (it answered with a rejection; no answer within the timeout is `connection timed out`).
- `io` — `connection refused` (nothing listens on the port), `connection timed out` when the connect or the handshake did not complete within the timeout, `wire version mismatch`, `handshake failed` (`the server closed the connection` before the handshake finished, or `unexpected reply`), `transport ... unavailable`, `transport upgrade failed`, `connect failed: <reason>` for any other socket error, or, where no event loop is attached (a program embedding Rayforce that has not called `ray_poll_create` and `ray_runtime_set_poll`), `no event loop to connect to HOST:PORT from`.

The optional timeout bounds **both** the TCP connect and the handshake I/O. A blocking `connect()` ignores socket send/receive timeouts, so without an explicit bound a dead or packet-filtered peer would otherwise hang for the operating-system default (often minutes). When omitted, a default budget of 5 seconds applies.

Options dict keys (all optional; keys must be symbols):

| Key | Value | Absent means |
|---|---|---|
| `timeout` | Connect + handshake budget in ms, as the bare-integer form. | 5 seconds. |
| `compress` | Threshold in bytes: `0N` never compresses, `0` always does, `n` compresses payloads larger than `n`. | Loopback links never compress; others use 2,000. |
| `keepalive` | Dead-peer budget in ms, or `0N` to turn detection off. `0` is rejected. | Detection on, 60-second budget. |
| `transport` | A symbol: `auto` moves the connection to shared memory when the peer is on this host and to RDMA when it is on another and both hosts have a device, else stays on TCP; `tcp` never moves; `shm` or `rdma` insists on that transport and fails the open with `io` when the peer refuses it or it is unavailable. | The process policy, `(.ipc.transport)`. |

**Dead-peer detection.** A peer can become unreachable without closing the socket: a suspended host, a NAT or firewall that silently drops the flow, or a machine that loses power. No reset ever arrives. Without detection the handle stays open forever, and `.ipc.on.close` never fires. To prevent that, outbound connections enable TCP keepalive: after half the budget of silence the kernel starts probing, and it declares the peer dead about one budget after the peer last sent anything. The connection is then torn down like any other failure: a pending `.ipc.send` returns `io` and `.ipc.on.close` fires. A peer that is alive answers the probes from its kernel, even while it is busy evaluating, so a long query is never cut off.

Keepalive only probes while none of our data is waiting for acknowledgement. Passing an explicit `keepalive` budget also bounds how long sent data may stay unacknowledged (`TCP_USER_TIMEOUT` on Linux), which catches a peer that vanishes mid-request. The cost is that a live peer which stops **reading** for that long also counts as dead: a large request to a server busy with something else, for example. The default does not set this bound. In that case a peer that vanishes with our data in flight is dropped by the operating system's retransmission limit, which is about 15 minutes on Linux. The budget is applied in whole seconds for the probe schedule. The wait before the first probe and the interval between probes are each capped at 32767 seconds (about 9 hours), the largest value Linux accepts. A budget above 65,534,000 ms (about 18 hours) therefore starts probing after 32767 seconds, and the peer is declared dead before the full budget has passed. Platforms without these socket options skip them.

The handshake exchanges a 2-byte `{wire_version, auth_flag}` greeting. A wire-version mismatch closes the connection before any payload is exchanged; the server first replies with its own version, so `.ipc.open` raises `io` with `wire version mismatch`. The second byte also carries the transport capability each side offers; see [Transports](../storage/ipc.md#transports) for how a connection then moves off TCP, and `(.ipc.handle h)` to see where it landed.

```text
;; Unauthenticated
(set h (.ipc.open "127.0.0.1:5000"))

;; With credentials (server started with -u or -U)
(set h (.ipc.open "127.0.0.1:5000:admin:secret123"))

;; Fail fast if the peer doesn't answer within 2 seconds
(set h (.ipc.open "127.0.0.1:5000" 2000))

;; Declare the peer dead after ~10s of silence or unacknowledged data
(set h (.ipc.open "127.0.0.1:5000" (dict [keepalive] [10000])))

;; Stay on TCP even though the server is on this host
(set h (.ipc.open "127.0.0.1:5000" (dict ['transport] ['tcp])))

;; Insist on RDMA: an `io` error if either side has no device
(set h (.ipc.open "10.99.0.2:5000" (dict ['transport] ['rdma])))
(get (.ipc.handle h) 'transport)
;; => rdma
```

## `.ipc.send` { #ipc-send }

Signature: `(.ipc.send h msg)` or `(.ipc.send h msg timeout-ms)`. Sends `msg` synchronously — blocks until the peer replies, or until the optional deadline expires.

The receiving side's behaviour depends on `msg`'s type:

| Payload | Peer behaviour |
|---|---|
| `STR` | Parsed as Rayfall, evaluated, result returned. |
| anything else | Passed straight into `ray_eval` — identity for plain data, execution for an expression list. |

Errors: `type` (`h` not an `i64`/`i32`, `msg` not serialisable, or the timeout not an integer), `domain` (timeout `0` or negative), `rank` (not 2 or 3 arguments), `io` (handle does not name an open connection, the deadline expired, the send has no timeout and its connection is being closed by this side (`connection closing`, see below), or writing the request failed: `ipc send failed; connection closed`. Part of the request may already be on the wire, so the connection is closed and `.ipc.on.close` fires; on a shared-memory or RDMA connection also when an earlier Ctrl-C was never confirmed by the server, see [the transports](../storage/ipc.md)). Server-side errors are returned as error objects too — `.ipc.send` does not raise them, the caller decides what to do. Caught with `try`, such an error has the server's frames as `remote`: `{file line col}` dicts, innermost first, as `trace` has the local ones; a `-U` server sends only the frames in the request's own text and one `{hidden: n}` for the rest (see [Errors From a Server](../guides/errors.md#errors-from-a-server)). A reply that cannot be serialized (nested deeper than 512 levels, or a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output) comes back as a `limit` error, and the connection stays open.

**A connection this side is closing.** While a connection is being closed by this side, after `.ipc.close h` and while its `.ipc.on.close` hook runs, `.ipc.send` on it without a timeout raises `io` (`connection closing`) and writes nothing. The same holds for every connection while the runtime shuts down, including those it has not closed yet and those a close hook opens. The peer is still there, but one that never answered would hold up the close, and the process's exit, forever. Pass a timeout to wait for the reply. This is not the busy-handle refusal, which is checked first: an `.ipc.send` on a handle whose reply another `.ipc.send` further down the stack is already waiting for (a hook sending on the handle it was called for) raises `io` (`nested sync send on busy handle`), with or without a timeout. Nor is it the deadline below: a send with a timeout on a closing connection writes its request and waits for the reply cooperatively, up to the deadline as described there. `.ipc.post` is never refused this way and has no deadline: on a connection closed by this side it writes the whole message, blocking while the peer does not read (see [`.ipc.post`](#ipc-post)).

**Deadline.** A timeout bounds the transport side of the call, not the whole call. Writing is cut off on time: draining any multicast bytes already queued on the connection and then writing the request stop when `timeout-ms` passes, so a peer that does not read fails the call at the deadline. Waiting for the reply is checked, not cut off. The wait receives the connection in bounded turns. A turn completes receive phases (a message is received in two: its header, then its body) and dispatches each message it completes (see below), and it stops after a fixed number of phases. When a turn ends because nothing more has arrived, the wait takes the reply if it is there, and only then looks at the deadline. When a turn ends because it reached its bound, the next turn starts straight away: neither the reply nor the deadline is looked at in between.

- **Timeout.** A turn finds nothing more to read, no reply has arrived, and `timeout-ms` has passed: `.ipc.send` returns `io` (`ipc send timed out after N ms; connection closed`). This is the case for a peer that is still evaluating the request, has stopped answering, or sends messages with gaps between them.
- **Late return.** Evaluating a message from the peer, or running its `.ipc.on.async` hook, is not interrupted when the deadline passes, so the call can return later than `timeout-ms`. A reply that has arrived by the time the deadline is looked at is returned, not the timeout error, even if it came after `timeout-ms`.
- **No wall-clock bound.** A peer that keeps the connection full, so that every turn reaches its bound before it runs dry (it sends faster than its messages are dispatched), keeps the wait from looking at the deadline, the reply or a Ctrl-C for as long as it does. The deadline then gives no bound at all: the call returns only after such a turn finds nothing more to read.

`0N` means no deadline, the same as leaving the argument out. On expiry the connection is **closed** and `.ipc.on.close` fires. A reply carries no request id, so a reply that arrived later would otherwise be taken as the answer to the next `.ipc.send` on the handle. Reconnect with `.ipc.open`. Before closing, the client tries to send the same cancellation request as Ctrl-C. Cancellation is cooperative: the server may keep working if it does not check for cancellation. Use a deadline where you know the call's latency budget: a cheap poll can have a tight one, while a long query should have a loose one or none. For a peer that disappears without closing the connection, see dead-peer detection under [`.ipc.open`](#ipc-open).

While waiting for its response, `.ipc.send` keeps servicing the connection: an async message pushed by the peer in the meantime is dispatched (evaluated, or routed through `.ipc.on.async`) before the round-trip returns, and a sync request arriving from the peer is answered. Frames are never silently swallowed by the wait.

It services **only that connection**. The wait runs on the thread that called `.ipc.send`, and that thread's poll loop does not run until the call returns. A server whose hook, timer or request calls `.ipc.send` reads no other connection meanwhile, accepts no new one and fires no timer, so one slow peer holds up every client of that server. A deadline limits how long such a call waits on a peer that does not read its request or does not answer. It does not bound the total stall for other clients: messages and requests from the peer that are dispatched during the wait run to their end first, and the deadline does not interrupt them; a peer that keeps the connection full is not bounded at all (see **Deadline** above).

```text
;; String-form query
(.ipc.send h "(select {from: trades where: (> price 100) take: 10})")

;; Expression form — dict stays unevaluated until the server processes it
(.ipc.send h (list select {from: trades by: sym total: (sum qty)}))

;; Give up (and drop the connection) if no answer within 5 seconds
(.ipc.send h "(count trades)" 5000)

;; Plain data round-trips
(.ipc.send h 42)         ;; => 42
(.ipc.send h (til 1000)) ;; => the same vector
```

For async fire-and-forget, see `.ipc.post` below. See [IPC & Serialization](../storage/ipc.md) for the wire format and message-type byte.

### Remote assignments { #remote-assignments }

The reply to `.ipc.send` is the value of the expression the peer evaluated, and `set` and `let` evaluate to the value they bind. So `(.ipc.send h "(set x expr)")` sends the whole value of `expr` back to the caller. That costs the transfer and the memory on both sides. Past the 256 MiB decoded payload limit ([IPC & Serialization](../storage/ipc.md)), the call fails for the caller with an `io` error, although the assignment succeeded on the server. After receiving this payload-limit error, the caller can send another request on the same connection.

To assign without receiving the value, make the expression return `null`: `(do (set x expr) null)`. Only a null crosses the wire, and an error raised on the server still comes back as the reply. `.ipc.post` sends no reply at all, so it avoids the transfer too, but it also drops a server error.

```text
(set h (.ipc.open "127.0.0.1:5078"))
(.ipc.send h "(set e1 (til 50000000))")            ;; a 400 MB vector
;; => io error: IPC result exceeds the 256 MiB decoded payload limit
(.ipc.send h "(+ 20 22)")                         ;; => 42
(.ipc.send h "(do (set e2 (til 50000000)) null)")  ;; => null
(.ipc.send h "(list (count e1) (count e2))")       ;; => [50000000 50000000]
```

## `.ipc.post` { #ipc-post }

Signature: `(.ipc.post h msg)`. Sends `msg` asynchronously — fire-and-forget. Unlike `.ipc.send`, it does **not** wait for a reply: the peer runs the message through its `.ipc.on.async` hook (or default evaluation) and sends nothing back.

Not waiting for a reply is not the same as never waiting. `.ipc.post` writes the whole message before it returns: first any bytes already queued on the connection (multicast fan-out), then the message itself. When the peer is not reading (busy evaluating, or slow) and the socket buffer, or the ring of a shared-memory or RDMA connection, is full, `.ipc.post` blocks the calling thread until the peer makes room. There is no deadline, and the thread's poll loop does not run meanwhile, so a server that posts to a stalled client stops serving its other clients until that client reads. The message is not put on the connection's transmit queue, so `.ipc.txlimit` does not bound it and the queue figures of `.ipc.handle` do not count it. The one exception is the close hook of a connection closed by anything other than `.ipc.close` or the process shutting down (see [`.ipc.close`](#ipc-close)): there `.ipc.post` raises `io` instead of waiting when bytes are still queued on the connection or the message cannot go out at once.

Because no response is returned, the only failures the caller can observe are **local** ones. A remote evaluation error is logged on the receiving side and dropped — it never reaches the sender.

A server with a journal open (`-l`/`-L` or [`.log.open`](log.md#log-open)) does not journal a posted message by default, so its effects are not rebuilt on recovery. With the posts switch on (`--log-posts 1` or [`(.log.posts 1)`](log.md#log-posts)) the message is journaled before it is evaluated, like a request sent with `.ipc.send`, and replay rebuilds its effects, without running the `.ipc.on.async` hook. Read [`.log.posts`](log.md#log-posts) before turning it on: under `-L` each post costs an `fsync`, about 5 ms on x86 with an NVMe disk, and the functions a post names must exist when the journal is replayed.

Returns the null object on a successful local send. Errors: `type` (`h` not an `i64`/`i32`, or `msg` not serialisable), `io` (`ipc async send failed`: the handle names no open connection, the message could not be framed, the write failed, or, in such a close hook, the message could not go out at once).

```text
;; Client → server: push a state update and move on — no round-trip.
;; The string payload is parsed and evaluated remotely, just like `.ipc.send`.
(.ipc.post h "(set last-update 42)")

;; Server → client: push through the handle a hook received.  The client
;; evaluates the message when it next services the connection — in its
;; poll loop, or while blocked inside one of its own `.ipc.send` waits.
(set .ipc.on.open (fn [h] (.ipc.post h "(println \"welcome\")")))
```

## `.ipc.close` { #ipc-close }

Signature: `(.ipc.close h)`. Closes the connection for the handle — either an outbound handle from `.ipc.open` or an inbound one a server-side hook received (a server can kick a client). Closing an inbound connection fires `.ipc.on.close` as usual. Returns the null object. A handle that is closed, or is being closed, is left as it is: `.ipc.close` of one does nothing, so a close hook may close its own handle or any other, and the hook runs at most once for each connection (for the exceptions at process exit, see [`.ipc.on.close`](../storage/ipc-hooks.md)). While its close hook runs, a handle still answers `(.ipc.handle h)`, and `.ipc.post` and `.ipc.send` on it work while the peer is there, over TCP and over shared memory alike. Only a connection closed by `.ipc.close` (or by the process shutting down) counts as closed by this side. On such a connection, and on any connection while the runtime shuts down, an `.ipc.send` without a timeout raises `io` (`connection closing`) and writes nothing, so that a peer that never answers cannot hold up the close or the process's exit; one with a timeout is sent and waits up to it (see [A connection this side is closing](#ipc-send)). Every other close counts as not closed by this side: the peer closed or reset the connection, it was dropped because its queue was full, or this side gave it up over a failure: an `.ipc.send` deadline expired, a Ctrl-C or an `.ipc.send` was refused because an earlier cancel was never confirmed, writing a request failed, or the peer sent a frame that is not a valid message. In the close hook of such a connection, `.ipc.post` raises `io` instead of waiting for the peer to read: when bytes are still queued on the connection, or the socket (or ring) does not take the whole message at once. A message cut short there ends the connection's writes. `.ipc.send` has no such exception, so give one there a time limit.

```text
(.ipc.close h)
```

## `.ipc.handle` { #ipc-handle }

Signature: `(.ipc.handle)` — variadic but invoked with no args by convention.

Returns the handle of the connection that triggered the currently-executing server-side hook (`.ipc.on.open`, `.on.close`, `.on.sync`, `.on.async`, `.on.auth`). Outside any hook it returns `-1`.

Given a live connection handle, `(.ipc.handle h)` instead returns that connection's view: `handle`, `inbound` (accepted here, or opened by `.ipc.open`), `transport` (`tcp`, `shm` or `rdma`: where its bytes go), and the transmit-queue figures `limit_bytes`, `limit_frames`, `queued_bytes`, `queued_frames`, `hwm_bytes` (see `.ipc.txlimit` in [IPC & Serialization](../storage/ipc.md#ipctxlimit)).

This is the only way to read the handle inside `on.sync` / `on.async` / `on.auth`, whose lambda signatures don't include `h`. For `on.open` and `on.close` the value always equals the `h` argument the hook receives.

```lisp
;; Server-side
(set .ipc.on.open
     (fn [h] (println "opened handle=" (.ipc.handle) " arg=" h)))

;; Outside any hook
(.ipc.handle)
;; => -1
```

## `.ipc.handles` { #ipc-handles }

Signature: `(.ipc.handles)`. It takes no argument; any argument is a `rank` error.

Returns a table with one row per open IPC connection of this process, in handle order: the connections it accepted and the ones it opened with `.ipc.open`. Only connections past the handshake are listed, the same set `(.ipc.handle h)` answers for. The columns are the keys of `(.ipc.handle h)`, in that order, then `opened`:

| Column | Type | Meaning |
|---|---|---|
| `handle` | i64 | The connection's handle. |
| `inbound` | b8 | Accepted here (`true`) or opened by `.ipc.open` (`false`). |
| `transport` | sym | Where its bytes go: `tcp`, `shm` or `rdma`. |
| `limit_bytes`, `limit_frames` | i64 | Its transmit backlog limits (`.ipc.txlimit`; `0` frames is unlimited). |
| `queued_bytes`, `queued_frames` | i64 | Its backlog right now. |
| `hwm_bytes` | i64 | The largest backlog it has held. |
| `opened` | timestamp | When it was accepted or opened. |

With no connection open it returns an empty table with these columns. It only reads state, so it is not restricted: a client of a `-U` server can call it to watch the server's connections, for example a subscriber whose `queued_bytes` keeps growing.

```lisp
(select {handle: handle queued_bytes: queued_bytes from: (.ipc.handles) where: (> queued_bytes 1048576)})
(count (.ipc.handles))
```

## `.ipc.transport` { #ipc-transport }

Signature: `(.ipc.transport)` reads the process's transport policy; `(.ipc.transport 'policy)` sets it and returns it. The policy is a symbol:

| Policy | As a client (`.ipc.open` without a `transport` option) | As a server |
|---|---|---|
| `auto` | Asks for shared memory when the peer is on this host, for RDMA when it is on another host and both have a device; stays on TCP otherwise. The default. | Offers shared memory to a peer on this host (up to 2 GB of rings at once, 63 connections; the rest stay on TCP) and RDMA to one on another (up to 2 GB of registered memory, 16 connections; the rest stay on TCP). |
| `tcp` | Never asks: the connection stays on TCP. | Offers nothing: every connection stays on TCP. |
| `shm` | Asks for shared memory only, and fails the open with `io` when it is not granted. | Offers shared memory only. |
| `rdma` | Asks for RDMA only, and fails the open with `io` when it is not granted. | Offers RDMA only. |

A connection that has already moved keeps its transport when the policy changes. The policy is restricted: it decides what the process offers its peers. A `transport` option on `.ipc.open` overrides it for that one connection.

```lisp
(.ipc.transport)         ;; => auto
(.ipc.transport 'tcp)    ;; => tcp — from now on nothing moves off TCP
(.ipc.transport 'bogus)  ;; domain error
```

## `.ipc.rxtime` { #ipc-rxtime }

Signature: `(.ipc.rxtime)` reads whether receive timing is on; `(.ipc.rxtime 1)` turns it on and `(.ipc.rxtime 0)` off. Returns the setting in force, `0` or `1`. Off by default, and back to off in a new runtime.

With it on, the server reads each inbound plain-TCP connection with kernel receive stamps (`SO_TIMESTAMPNS`, read with `recvmsg`), and a request's arrival is the kernel's receive time of the request's **final byte**: the stamp the read that completed the frame reports. It counts the time the request sat in the socket buffer while the server was busy, so `start - arrived` estimates the request's wait after it was fully received, on the server's clock alone, with no network time and no clock sync between client and server. It is not an exact queue latency: the time the earlier bytes took to arrive is not in it. `.ipc.arrived` reads it inside a request (its `.ipc.on.sync` or `.ipc.on.async` hook included), and `.sys.querylog.timing` keeps it with each logged query.

It is an estimate, and it is left out (null) rather than made up:

- Linux only. Elsewhere `(.ipc.rxtime 1)` answers `0`.
- Inbound plain TCP only: a connection that moved to shared memory or RDMA (`.ipc.transport`), and an outbound connection, have no arrival.
- The kernel turns stamping on a short while after the first socket asks for it, and a connection starts reading with stamps at its next frame: the first requests after `(.ipc.rxtime 1)` may have no arrival.
- No arrival when the read carried no stamp or a truncated one, or when the stamp is later than the start (the wall clock stepped back).
- The stamp is that of the packet holding the final byte; a packet the kernel merged on receive (GRO) carries its first segment's time.

With it off, the server reads every connection exactly as before. Restricted: it changes how the server reads every connection.

```lisp
(.ipc.rxtime 1)   ;; => 1 (0 where it is not built)
(.ipc.rxtime)     ;; => 1
```

## `.ipc.arrived` { #ipc-arrived }

Signature: `(.ipc.arrived)`. When the IPC request being served arrived, as a timestamp: the kernel's receive time of its final byte (see `.ipc.rxtime`). Null outside a request, in an `.ipc.on.open` or `.ipc.on.close` hook (which are no request, even when one runs inside another connection's request, as the close of a connection that request closes does), and when the arrival is not known. Inside a request evaluated while another waits (a nested one), it is the nested request's; the outer request's comes back after it. An `.ipc.on.sync` or `.ipc.on.async` hook calls it to log the request's wait with the request, without a change to the hook's arguments:

```lisp
(set .ipc.on.sync (fn [m] (do (set waited (- (.time.utc) (.ipc.arrived))) (eval (parse m)))))
```

## Server-side connection hooks

The five `.ipc.on.*` slots are user-settable lambdas that intercept the server connection lifecycle. They are not part of the builtin table — install them with plain `set`:

```lisp
(set .ipc.on.open  (fn [h] (println "+ " h)))
(set .ipc.on.close (fn [h] (println "- " h)))
(set .ipc.on.sync  (fn [m] (eval (parse m))))
(set .ipc.on.async (fn [m] (eval (parse m))))
(set .ipc.on.auth  (fn [u p] (!= u "ban")))   ;; runs AFTER password check
```

See [IPC Connection Hooks](../storage/ipc-hooks.md) for full semantics: install/clear rules, per-hook error handling, restricted-mode interaction, the reserved-namespace carve-out, and the rejection contract for `.ipc.on.auth`.

## See also

- [IPC & Serialization](../storage/ipc.md) — server setup, authentication modes, wire format, compression, supported types.
- [IPC Connection Hooks](../storage/ipc-hooks.md) — server-side `.ipc.on.*` reference.
- [REPL — `.repl.connect`](repl.md) — a thin wrapper over `.ipc.open` that points the local REPL prompt at a remote server.
