# `.ipc.*` — connection IPC

Connect to a Rayforce server (`./rayforce -p <port>`) and exchange messages. A connection opens over TCP; between two Rayforce processes it then moves to a faster transport when both sides can — shared-memory rings on one host, RDMA across hosts — and stays on TCP otherwise (see [Transports](../storage/ipc.md#transports)). The wire format is the same compact binary serialisation used for `ser`/`de`, with automatic delta+RLE compression for payloads larger than 2,000 bytes on TCP links that leave the host. The connection builtins live here; the server-side connection hooks (`.ipc.on.open` / `.on.close` / `.on.sync` / `.on.async` / `.on.auth`) live on the [IPC Connection Hooks](../storage/ipc-hooks.md) page — they are user-settable lambda slots, not registered builtins, so they don't appear in the reference table below.

!!! note "One handle namespace"
    A handle is a handle, whichever side of the wire you are on: the `i64` returned by `.ipc.open` and the `h` a server-side hook receives (or reads via `.ipc.handle`) name connections in the same namespace, and `.ipc.send`, `.ipc.post`, and `.ipc.close` accept either. A server can therefore push messages back through the handle its hooks were given — from inside the hook or any time later. Handles are only meaningful inside the process that owns the connection; they are not stable identifiers across processes or reconnects.

!!! note "Restricted under `-U`"
    `.ipc.open`, `.ipc.close`, `.ipc.send`, and `.ipc.post` are `RAY_FN_RESTRICTED` — IPC chaining is blocked on a `-U` server (a peer cannot dial outward to a third server). `.ipc.defer`, `.ipc.reply`, and `.ipc.reply.err` are restricted too: a deferred reply speaks for the server on another client's connection. `.ipc.handle`, `.ipc.handles` and `.ipc.deferred` are always available: hooks read the current connection ID, a client of a `-U` server can list its connections, and it can count its deferred requests.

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
| [`.ipc.defer`](#deferred-sync-replies) | variadic | restricted | Inside `.ipc.on.sync`, defer the reply to the sync request being handled: returns its token, the hook's value is not sent, and once the hook returns reads on its connection pause until `.ipc.reply` or `.ipc.reply.err` answers the token, or a `limit` error is sent at the timeout (default 30000 ms, at most 86400000) |
| [`.ipc.reply`](#deferred-sync-replies) | binary | restricted | Complete deferred request `token` with `value`; returns `true`. If an earlier reply is pending, transmission and read resumption wait for it |
| [`.ipc.reply.err`](#deferred-sync-replies) | binary | restricted | Complete deferred request `token` with an error carrying `message`; returns `true`. If an earlier reply is pending, transmission and read resumption wait for it |
| [`.ipc.deferred`](#deferred-sync-replies) | variadic | — | How many deferred sync requests are outstanding on the calling thread (its poll loop). Allowed under `-U` |
| [`.ipc.rxtime`](#ipc-rxtime) | variadic | restricted | Read or set receive timing (Linux, plain TCP, off by default): inbound requests carry the kernel's receive time of their final byte, read by `.ipc.arrived` and `.sys.querylog.timing`; returns the setting in force |
| [`.ipc.hangup`](#ipc-hangup) | variadic | restricted | Read or set whether a sync request whose client hung up (closed, reset or half-closed its connection) stops at its next checkpoint with a cancel error (off by default); returns the setting in force |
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

Errors: `type` (`h` not an `i64`/`i32`, `msg` not serialisable, or the timeout not an integer), `domain` (timeout `0` or negative), `rank` (not 2 or 3 arguments), `io` (handle does not name an open connection, the deadline expired, the send has no timeout and its connection is being closed by this side (`connection closing`, see below), the handle has a [deferred reply](#deferred-sync-replies) outstanding (`sync send on handle with deferred reply`, with or without a timeout), or writing the request failed: `ipc send failed; connection closed`. Part of the request may already be on the wire, so the connection is closed and `.ipc.on.close` fires; on a shared-memory or RDMA connection also when an earlier Ctrl-C was never confirmed by the server, see [the transports](../storage/ipc.md)). Server-side errors are returned as error objects too — `.ipc.send` does not raise them, the caller decides what to do. Caught with `try`, such an error has the server's frames as `remote`: `{file line col}` dicts, innermost first, as `trace` has the local ones; a `-U` server sends only the frames in the request's own text and one `{hidden: n}` for the rest (see [Errors From a Server](../guides/errors.md#errors-from-a-server)). A reply that cannot be serialized (nested deeper than 512 levels, or a value that [repeats its parts](../data-types/collections.md#values-that-repeat-their-parts) beyond 1 GiB of extra output) comes back as a `limit` error, and the connection stays open.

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

## Deferred sync replies { #deferred-sync-replies }

A `.ipc.on.sync` hook can answer a sync request after it returns. Inside the hook, `(.ipc.defer [timeout-ms])` defers the request being handled and returns its token, an `i64`. The hook's value is then not sent. Once the hook returns, reads on that connection pause: the client's next frame waits in its socket until the reply goes out. The server keeps serving every other connection, its timers and its async messages meanwhile. Nothing runs in the background and no loop is nested. The reply is sent by whatever code calls `.ipc.reply`: another connection's request, a timer, and so on.

```lisp
(set .ipc.on.sync (fn [m]
  (if (== m "slow")
      (do (set tok (.ipc.defer 5000)) 0)   ;; the 0 is not sent
      (eval (parse m)))))
;; later, on another connection's request:
(.ipc.reply tok 42)             ;; => true; the slow client's send returns 42
(.ipc.reply.err tok "not now")  ;; or an error: the client gets domain, "not now"
```

A deferred request ends once, in the first of these ways:

| Ends with | The client receives |
|---|---|
| `(.ipc.reply token value)` | `value` |
| `(.ipc.reply.err token message)` | an error, code `domain`, carrying `message` |
| the timeout (default 30000 ms; 1 to 86400000) | an error, code `limit` |
| the hook raising an error after `.ipc.defer` | that error |
| the request having gone past `--query-time` or `--query-mem` by the time the hook returns, even when the hook caught that error and returned a value | an error, code `limit`, sent when the hook returns |
| a cancel from the client (Ctrl-C, or its send deadline) that arrives while the hook is still running after `.ipc.defer`, and the hook returns without raising | an error, code `cancel`, sent when the hook returns |
| the connection closing (when the server notices a half-close or a reset depends on the platform's poll backend, see Limits) | nothing is sent; the close hook fires once, with the [usual exceptions](../storage/ipc-hooks.md) at process exit |

Each of the first six unlinks the deferral, deletes its timer, and resumes reads on the connection (later, when the reply is held behind an earlier request's, see Limits). A token is unique to the process and never reused: once it has ended, `.ipc.reply` and `.ipc.reply.err` refuse it with a `domain` error.

Deferrals are kept per thread: the thread whose poll loop served the request (in the `rayforce` binary, its one serving thread). `(.ipc.deferred)` is how many requests are outstanding on the calling thread, and `.ipc.reply` and `.ipc.reply.err` find only a token deferred on that thread; a token from another thread is refused with the same `domain` error as an ended one. Only an embedder that runs `ray_poll_run` on several threads sees the difference.

What bounds a deferred request:

- **Before it is deferred, and until the hook returns:** the hook is an ordinary request. `--query-time` and `--query-mem` (see [the REPL page](../language/repl.md)) bound it from when it starts evaluating until the hook returns, and are checked against the request's final result: a request that went past either one, after `.ipc.defer` too, answers their `limit` error as the reply when the hook returns, even when the hook caught that error and returned a value. The deferral then ends at once.
- **After the hook returns:** neither limit applies. The time the request waits for `.ipc.reply` is not counted against `--query-time`, and what the code that later calls `.ipc.reply` evaluates is counted against that code's own request, not against the deferred one.
- **The deferral timeout** (`.ipc.defer`'s argument) is its own one-shot timer, one per deferral, separate from `--query-time`. It counts from the call to `.ipc.defer`, not from the start of the request. It sits on the poll loop's timer heap, the one `.time.timer.set` uses, so it fires only when the loop is back in its poll: while another request or a timer callback runs, an expired deferral is answered late, when that one returns. Its id comes from the same sequence as `.time.timer.set` ids and is not returned, so the ids `.time.timer.set` gives may skip numbers. `.time.timer.del` given that id deletes it, and the deferral then has no deadline of its own (another deferral's timer that fires still answers every expired one).

Limits:

- `.ipc.defer` works only inside `.ipc.on.sync` while it handles a sync request, and only once per request. Outside that it raises a `domain` error. A second `.ipc.defer` in the same request raises one too, which the hook then sends as its error.
- One deferred request per connection: once the hook returns, the connection reads nothing else until the deferred request is answered. A client that pipelines requests waits for that reply before the next request is read. From the call to `.ipc.defer` until the reply is sent, a synchronous `.ipc.send` on that server-side handle returns an `io` error (`sync send on handle with deferred reply`) without writing a request. This also applies inside the hook that deferred: waiting for the callback's response would read the client's next pipelined request and answer it before the deferred one. So once `.ipc.defer` has run, the deferred reply is the next reply the connection sends, unless the request was read inside another request's hook (the next point). Requests pipelined before `.ipc.defer` are not ordered against it. A callback made before `.ipc.defer` works as it does for any request: it reads whatever the client pipelined, as any callback does, and that request's reply can go out before the deferred one. To call the client back, do it before `.ipc.defer`.
- A request cannot be deferred while a synchronous `.ipc.send` is waiting for its response on the same connection: `.ipc.defer` raises an `io` error (`.ipc.defer: a sync send is waiting on this connection`), and nothing is deferred or paused. Deferring would pause the reads that bring the send its response. The hook can still answer the request with its value; if it does not catch the error, the error is the reply. This happens on either side of a connection: a gateway waits on an upstream, which calls it back on that handle before answering, or a hook calls its client back and that wait reads another request the client had pipelined. A send waiting on another handle does not matter, nor does one whose response has already been read. A request read right behind that response may therefore defer before the hook that made the callback goes on. That hook's own request came first and its reply, a value or an error, goes out when the hook returns, ahead of the deferred one. It cannot be deferred as well: its own `.ipc.defer` raises a `domain` error. When the deferred request ends before that hook returns (either hook, or the request of another client it waits for, calls `.ipc.reply` or `.ipc.reply.err`; or the deferring hook raises, passes a query limit, or is cancelled), its reply is held. Its token has ended, `(.ipc.deferred)` no longer counts it, and `.ipc.reply` still returns `true`, but reads on the connection stay paused until the first hook's reply has been sent. The held reply follows, and then the next pipelined request is read. Until then that hook's own `.ipc.defer`, and a synchronous `.ipc.send` on the handle, are refused as if the request were still outstanding. If the connection closes first, the held reply is not sent.
- A request cannot be deferred while `.ipc.open` is still setting up the connection it came on. With a transport other than `'tcp`, `.ipc.open` exchanges several frames with the server after the login, and a server that calls back meanwhile (a synchronous `.ipc.send` in its `.ipc.on.open` hook, say) has its request run before `.ipc.open` returns. `.ipc.defer` then raises an `io` error (`.ipc.defer: .ipc.open is still negotiating this connection`), and nothing is deferred or paused: a pause would stop the frames the open waits for, and with them the whole loop until the open gave up. As above, the hook can answer with its value, or its error is the reply. Once `.ipc.open` has returned, requests on the handle can be deferred as usual.
- When the connection closes, its deferral has ended by the time `.ipc.on.close` runs, and the hook may send on the handle as in any close: an `.ipc.send` with a timeout waits for the client's reply. A sync request the client pipelined behind the deferred one, read by that wait, is neither run nor answered.
- The reply is an ordinary `RAY_IPC_MSG_RESP` frame. Nothing changes on the wire, for the client or for a non-Rayforce peer.
- Sending the reply may block the caller. Except for a held reply (above), `.ipc.reply` and `.ipc.reply.err` write the reply before they return, with the same blocking write a synchronous reply uses: whatever was queued for that connection is flushed first, then the frame is written in full. The code that called them (another connection's hook, a timer callback) and the whole poll loop wait meanwhile; no other connection is served. A deferred client that does not read its connection (its socket, or the shared-memory ring it moved to) can hold the loop there, as it can for any reply today, and so can the timeout's `limit` reply, which is written the same way from the loop's timer. A large `value` takes as long to send as it would as a synchronous reply.
- A cancel the client sent while its request waited is delivered as that request's reply, an error with code `cancel`, so it does not cancel the client's next request. A cancel that arrives while the hook still runs ends the request when the hook returns; one that arrives after that is answered when the reply or the timeout is due. On a connection moved to shared memory the cancel names its request: a late cancel for an earlier request is dropped, and the next reply confirms it to the client either way.
- A graceful half-close (a FIN: the client calls `shutdown(SHUT_WR)`, as `nc -N` does) is not the same as a reset (an RST, or a socket error). On TCP, on Linux (epoll) and macOS (kqueue), a client that half-closes after a deferred request still gets the reply, as it would for a synchronous request: the reply is written in full, then the connection closes. On those TCP backends a FIN that arrives while the request is deferred is not acted on until the reply is sent or the deadline passes, so a client that has gone away keeps its deferral open until then, for up to the timeout (30 s by default). On Windows (WSAPoll) a FIN may instead close the connection at once, before the reply is sent (see below). These half-close rules are stated for TCP only. On a connection moved to shared memory, the deferral still ends at its reply or its deadline, but whether a client that half-closes still gets the reply is not promised here.
- When a reset (or socket error) ends a deferral depends on the platform's poll backend. No backend promises prompt cleanup; the timeout is the only bound that holds everywhere.
  - Linux (epoll): as soon as epoll reports it (`EPOLLERR`/`EPOLLHUP`), which it does even while reads are paused. This is the socket's own state, so it holds on a connection moved to shared memory as well.
  - macOS (kqueue): reads are disabled, not removed, while a request is deferred. A FIN or reset reported together with the request itself is sorted then (a FIN keeps the connection for its reply, a reset closes it); one that comes later is seen only when the deferral ends, at the reply or at the timeout. The close hook then fires.
  - Windows (WSAPoll): any `POLLHUP`, `POLLERR` or `POLLNVAL` that WSAPoll reports while the request is deferred closes the connection when that poll pass handles it, with nothing sent. This backend does not tell a half-close from a reset. If WSAPoll reports a FIN as a hangup, a half-closed client loses its deferred reply. If it reports neither a FIN nor a reset, the deferral lasts until the reply or the timeout. The test suite does not cover the half-close or reset cases on Windows.
- If the hook raises after `.ipc.reply` or `.ipc.reply.err` has already answered its request, there is no reply left to carry the error. The server logs it to stderr and does not send it; this holds for a request sent with the verbose flag too.
- `.ipc.defer`, `.ipc.reply` and `.ipc.reply.err` are restricted: a `-U` server refuses them to a restricted peer. `.ipc.deferred` is allowed.
- Not covered: a non-blocking outbound request (`.ipc.send` on a deadline still blocks the caller), and fan-out to several upstreams. The deferred reply lets one server hold a slow request while it serves others; it does not make outbound sends asynchronous.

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

## `.ipc.hangup` { #ipc-hangup }

Signature: `(.ipc.hangup)` reads whether a sync request whose client hung up is stopped; `(.ipc.hangup 1)` turns that on and `(.ipc.hangup 0)` off. Returns the setting in force, `0` or `1`. **Off by default**, and back to off in a new runtime. Embedders set it with [`ray_ipc_hangup_cancel_set`](../c-api/core.md#ray_ipc_hangup_cancel_set-ray_ipc_hangup_cancel).

The server evaluates one request at a time. A sync request whose client has gone (killed, timed out, disconnected) still holds every other client until it ends, and nobody reads its answer. With the setting on:

- **What stops:** a sync request (a string or an expression, its `.ipc.on.sync` hook included) whose client closed its connection, reset it, or **half-closed** it, stops at its next cancel checkpoint, as at a client's cancel, and answers `cancel` with the message `the client of this request hung up`. The query log records it with status `cancel`. A sync `.ipc.send` the request is waiting in forwards a cancel to its own server and waits for that server's answer, as for a client's Ctrl-C.
- **Half-close:** a client that shuts down only its sending side (`shutdown(SHUT_WR)`, a `nc -N`-style client) after sending its request, and then waits to read the answer, **is taken as gone**: its request is cancelled and the answer it waits for is the cancel. The server cannot tell such a client from one that left. Do not turn the setting on for clients that half-close.
- **What is never stopped by it:** an async request (no client waits for it), a REPL line, the startup script, timers, and a sync request written to the journal (`-l`/`-L` or `.log.open`: replay runs it to its end, so a stop live would leave a state recovery does not rebuild).
- **Nested requests:** a request served while another waits in a sync send is watched for its own client only. When it returns, the outer request is watched again, and if the outer client left meanwhile the outer request stops at its first checkpoint back.
- **How it looks:** only the thread evaluating the request looks, at most every 10 ms, at its checkpoints, with a peek that leaves any bytes the client sent behind its request in the socket. Pool workers never look; they stop as at a cancel. A client that sent more bytes and is still connected is not gone.
- **Not a rollback:** what the request had already bound stays bound, as at a cancel.

With it off, a sync request whose client hung up runs to its end, or to `--query-time`, as before. One exception holds in both settings: a sync request's `.time.sleep` ends when its client hangs up, with the same `cancel` error.

Restricted: it changes how the server treats every client. A journaled call keeps the live setting during replay.

```lisp
(.ipc.hangup 1)   ;; => 1
(.ipc.hangup)     ;; => 1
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
