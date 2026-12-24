# IPC Connection Hooks

Five user-installable lambdas under `.ipc.on.*` that intercept the server-side connection lifecycle, plus the `.ipc.handle` accessor for the current connection's handle.

The handle a hook receives is a first-class connection handle — the same namespace `.ipc.open` allocates from. Pass it to `.ipc.post` (async push to the connected client), `.ipc.send` (sync round-trip), or `.ipc.close` (kick the client), from inside the hook or any time later. `on.open`, `on.sync`, `on.async` and `on.auth` fire for **inbound** connections only. `on.close` fires for **both** directions: a connection the process opened with `.ipc.open` reports its close too, so a receive-only client (a multicast subscriber, say) learns that the peer went away without probing. `(at (.ipc.handle h) 'inbound)` tells the two apart inside the hook.

!!! note "See also"
    The [IPC & Serialization](ipc.md) page documents the client-side `.ipc.open` / `.ipc.send` / `.ipc.close` and the wire format. Hooks live on the server and fire in response to inbound connections.

## Hook Overview

The server side exposes the inbound connection lifecycle to Rayfall code through five hook slots under `.ipc.on.*`. Each is a user-installable lambda; when unbound the server falls back to its built-in default, so installing a hook is purely opt-in.

| Name | Signature | Fires | Return value |
|---|---|---|---|
| `.ipc.on.open` | `(fn [h] ...)` | Inbound connection fully handshaked (and authed when `-u`/`-U` is on), just before the first header read. | Ignored. |
| `.ipc.on.close` | `(fn [h] ...)` | An established connection, inbound or outbound, about to close, before its socket is closed and per-conn state is freed. Fires at most once per connection, and once on each of these teardowns: the peer's close or reset, a socket error, a local `.ipc.close`, a connection this side gives up over a failure (an `.ipc.send` deadline, a refused cancel, a failed write, a malformed frame), a normal process shutdown, or a multicast eviction seen from the subscriber's side. Two exceptions, where it does not fire: `(exit n)` ends the process at once, without tearing connections down, so no close hook runs for any of them; and at a normal shutdown, a connection that a close hook opens is closed too, without a close hook of its own (see [the C API](../c-api/core.md)). Never fires for a connection that died mid-handshake. Inbound closes pair 1-to-1 with `.ipc.on.open`; outbound ones have no open event. | Ignored. |
| `.ipc.on.sync` | `(fn [m] ...)` | Inbound sync request, after the payload is deserialised into `m`. Replaces the default in-process `eval`. | Serialised and shipped to the client as the response, unless the hook called `.ipc.defer`: the reply then goes out later, through `.ipc.reply` or `.ipc.reply.err` (see [Deferred sync replies](../namespaces/ipc.md#deferred-sync-replies)). |
| `.ipc.on.async` | `(fn [m] ...)` | Inbound async message. Same dispatch point as `on.sync`, but the wire produces no response. With a journal open and the [posts switch](../namespaces/log.md#log-posts) on, the message is journaled like a sync request, and replay evaluates it without the hook, as it does for `on.sync`; with the switch off, the default, it is not journaled. | Ignored (errors are logged to stderr). |
| `.ipc.on.auth` | `(fn [u p] ...)` | After the constant-time secret compare in `-u`/`-U` auth passes. Servers started without auth never reach this hook. The password string `p` is cleared once the hook has returned and its answer is dropped, including when the hook answers `p` or raises it, unless the hook kept it (bound it to a name). | Truthy = accept connection, falsy / error = reject and close. |
| `.ipc.handle` | `(.ipc.handle)` | Builtin readable inside any of the five hooks above — returns the current connection's handle. | `-1` outside any hook. |

## Installing Hooks

Install with plain `set` or the colon binder:

```lisp
(set .ipc.on.open  (fn [h] (println "+ " h)))
(set .ipc.on.close (fn [h] (println "- " h)))

;; Server push: greet every client as soon as it connects, and remember
;; the handle for later pushes from anywhere on the server.
(set .ipc.on.open
     (fn [h] (set last-client h) (.ipc.post h "(println \"welcome\")")))

;; Sync hook receives the raw deserialised payload.  Strings need an
;; explicit parse before eval; the default in-server dispatch does this
;; for you, but a hook gets the message as-is.
(set .ipc.on.sync  (fn [m] (eval (parse m))))

;; Narrow auth: hook runs AFTER the password check, so it can only
;; deny extras — never widen access.  Here, deny the username "ban".
(set .ipc.on.auth  (fn [u p] (!= u "ban")))
```

!!! note "Reserved-namespace carve-out"
    The five `.ipc.on.*` names are the only dotted-reserved names a user can `set` — the rest of `.ipc.*` (`open`, `close`, `send`, `handle`) and every other system namespace (`.sys.*`, `.os.*`, `.csv.*`, …) stays unsettable and returns a `reserve` error on any binding attempt.

## Clearing Hooks

Clear a hook by assigning a non-lambda value:

```lisp
;; Cleared — server falls back to the default behaviour.
(set .ipc.on.open 0)
```

Anything that isn't a callable lambda is treated as "no hook installed", so a stale binding never wedges the server.

## Error Handling

| Hook | Error in hook body |
|---|---|
| `.ipc.on.open` / `.ipc.on.close` | Logged to stderr, swallowed. Connection teardown proceeds. |
| `.ipc.on.sync` | Serialised and shipped to the client as the response — same as a raw `eval` error. After `.ipc.defer`, that error is the reply, sent in place of the deferred one. |
| `.ipc.on.async` | Logged to stderr, dropped. No wire response on async. With query logging on, the request's [`.sys.querylog`](../namespaces/sys.md#sys-querylog-status) row still gets the error's code as its `status`. |
| `.ipc.on.auth` | Treated as reject. Same `0x01` handshake byte as a wrong-password rejection. |

## Restricted Mode

`.ipc.on.sync` and `.ipc.on.async` run under the same restricted-mode flag the inbound message would otherwise see: on a `-U` server the blocked-builtins list in [Authentication](ipc.md#authentication) applies inside the hook body too. `.ipc.on.open`, `.ipc.on.close` and `.ipc.on.auth` run as server code, outside any request. On a `-U` server only the server itself can install a hook: a restricted request can run neither `set` nor a `let` outside a frame it opened itself, the only ways to bind a hook name where a hook is looked up. A `.ipc.on.sync` or `.ipc.on.async` hook that evaluates the message (`(eval (parse m))`) inside its own body runs it in the hook's frame, which the request may bind in: the message can rebind the hook's own locals, though not the server's globals. Bind what the hook relies on after evaluating the message, or evaluate it in a separate lambda. The exception is a hook marked with [`.sys.trust`](../namespaces/sys.md#sys-trust), which runs unrestricted like any trusted lambda; never trust a hook that evaluates the message it is given.

## Reading the Current Handle

Inside any hook, `(.ipc.handle)` returns the handle of the connection that triggered the hook. Outside any hook it returns `-1`.

```lisp
(set .ipc.on.open
     (fn [h] (println "opened handle=" (.ipc.handle) "  arg=" h)))

;; Outside any hook:
(.ipc.handle)
;; => -1
```

The argument `h` passed to `on.open` / `on.close` always equals `(.ipc.handle)` at the moment the hook fires — the builtin is the only way to reach the handle from `on.sync` / `on.async` / `on.auth`, whose signatures don't include it directly.

A handle read here stays valid for the connection's lifetime: store it and `.ipc.post` to it later (publish/subscribe), or `.ipc.close` it to drop the client. After the connection closes, the integer may be reused by a future connection — don't cache handles across `on.close`.

Inside `on.close` the handle still resolves — `(.ipc.handle h)` answers, with `inbound` saying which direction closed — and a connection closed with `.ipc.close` (or by the process shutting down) still sends: the peer gets what the hook posts, and answers an `.ipc.send` with a time limit, before the close. An `.ipc.send` without a time limit is the exception: on a connection this side is closing, or on any connection while the runtime shuts down, it raises `io` (`connection closing`) with nothing written, since a peer that never answered would hold the close, and the process's exit, forever. Every other close, whether the peer's doing (it closed, or it was dropped because its queue was full) or a local failure (an `.ipc.send` deadline expired, a cancel was refused, a write failed, a frame was malformed), makes `.ipc.post` stop waiting for the peer to read: when bytes are still queued, or a message cannot go out at once, it raises `io` (see [`.ipc.close`](../namespaces/ipc.md#ipc-close)). `.ipc.send` has no such exception: give one there a time limit. The hook runs inside the poller's teardown of that connection; reconnect from a timer (`.time.timer.set`) rather than from inside the hook.

```lisp
;; a subscriber that notices its publisher dropped it
(set .ipc.on.close (fn [h]
  (if (not (at (.ipc.handle h) 'inbound))
      (.time.timer.set 1000 1 (fn [t] (reconnect-and-resubscribe)))
      null)))
```
