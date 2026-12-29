/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#ifndef RAY_SOCK_H
#define RAY_SOCK_H

#include "core/platform.h"

/* ===== Socket Abstraction ===== */

#ifdef RAY_OS_WINDOWS
  typedef intptr_t ray_sock_t;
  #define RAY_INVALID_SOCK ((ray_sock_t)-1)
#else
  typedef int ray_sock_t;
  #define RAY_INVALID_SOCK (-1)
#endif

ray_sock_t ray_sock_listen(uint16_t port);
/* Bind to one address: an IPv4 literal, or an IPv6 literal (anything with
 * a ':'), which listens on IPv6 only (IPV6_V6ONLY), "::" included.  host
 * NULL/empty means INADDR_ANY.  An unparseable host fails the listen (errno
 * EINVAL), never falls back.  Port 0 takes a free port from the kernel.
 *
 * On every OS the listen fails with EADDRINUSE while another socket
 * listens on the port, or is bound to it (not as a connection), on an
 * overlapping address of the same family: the same address, or the
 * wildcard ("0.0.0.0" or "::") and a specific address in either order (two
 * different specific addresses do not overlap, nor does an IPv6 address
 * overlap an IPv4 one).  It succeeds right after a restart, while the old
 * server's connections are still open or in TIME_WAIT.  How (#2612):
 *  - Linux: SO_REUSEADDR; the kernel refuses an overlap.
 *  - macOS: SO_REUSEADDR there compares exact addresses only, so the bind
 *    is tried without it first; when that is refused it is repeated with
 *    the option, and the overlapping addresses are probed (the family's
 *    wildcard for a specific host, each local address of the family for
 *    the wildcard).  A listener on an address the host no longer has is
 *    not seen; a dual-stack [::] listener counts as the wildcard of both
 *    families.  Another process's probe (the same fallback, for another
 *    address of the port) holds the wildcard for microseconds, so a hit is
 *    checked again 1, 2 and 3 ms later and refuses only if every check
 *    hits; a probe held across all four (its process stalled mid-probe)
 *    can still refuse a listen that would have succeeded.
 *  - Windows: SO_EXCLUSIVEADDRUSE. */
ray_sock_t ray_sock_listen_at(const char* host, uint16_t port);
/* The port a bound TCP socket is bound to (getsockname), and its address
 * as text in host (when host is not NULL; cap >= 46 holds any).  -1 when
 * s is not bound to an IPv4 or IPv6 address.  Whether s listens is not
 * asked: a poll knows its listeners by the mark ray_ipc_listen_at sets
 * (ray_poll_listener_port). */
int        ray_sock_listen_name(ray_sock_t s, char* host, size_t cap);
/* Split "HOST:REST" at the first ':', or "[V6]:REST" at the ':' after the
 * bracket: the host is [*host, *host + *hlen) without brackets, and REST
 * starts at s + *rest.  False when no ':' follows the host or a '[' is not
 * closed. */
bool       ray_sock_split_host(const char* s, size_t len, const char** host,
                               size_t* hlen, size_t* rest);
ray_sock_t ray_sock_accept(ray_sock_t srv);
/* Connect to host:port.  timeout_ms > 0 bounds the connect: the socket
 * connects non-blocking and waits at most timeout_ms for completion (a
 * blocking connect() ignores SO_*TIMEO and would otherwise hang for the
 * OS default), then the same value is applied as SO_RCVTIMEO/SO_SNDTIMEO
 * for the subsequent handshake I/O.  timeout_ms <= 0 = blocking connect,
 * no I/O timeout.  On a connect timeout, errno is set to ETIMEDOUT and
 * RAY_INVALID_SOCK is returned. */
ray_sock_t ray_sock_connect(const char* host, uint16_t port, int timeout_ms);
int64_t    ray_sock_send(ray_sock_t s, const void* buf, size_t len);
/* As ray_sock_send, but bounded by deadline_ms (monotonic, ray_time_now_ms):
 *   - < 0: no deadline, waits for room as long as it takes;
 *   - 0: no waiting: writes go on while the socket takes bytes, and the
 *     first that would wait fails;
 *   - > 0: no write starts once the clock reaches it — the first, one after
 *     a short write, one after a wait for room and the retry of a write a
 *     signal interrupted alike — and a wait ends by it.  Room appearing at
 *     or after the deadline takes nothing.
 * A failure returns -1 with errno (ETIMEDOUT for the deadline); the frame
 * may then be partly written, so the caller must treat the stream as
 * unusable. */
int64_t    ray_sock_send_until(ray_sock_t s, const void* buf, size_t len,
                               int64_t deadline_ms);
/* The same write loop over any byte stream, with its clock supplied (the
 * IPC transports use it; tests drive it with a simulated clock). */
typedef struct ray_send_io {
    /* Bytes taken now: > 0; 0 when none fits now; -1 a failure (errno set).
     * -1 with errno EINTR: interrupted with nothing taken; the loop retries
     * at once, after its deadline check (so never at or past a positive
     * deadline), without a wait or, for deadline 0 or none, a clock read. */
    int64_t (*write)(void* ctx, const uint8_t* buf, size_t len);
    /* Wait up to wait_ms (-1: unbounded) for room; -1 a failure (errno set)
     * ends the send.  Waking early is allowed: the loop looks again. */
    int     (*wait)(void* ctx, int wait_ms);
    int64_t (*now)(void* ctx);           /* monotonic ms */
    void*   ctx;
} ray_send_io_t;
int64_t    ray_send_until(const ray_send_io_t* io, const void* buf, size_t len,
                          int64_t deadline_ms);
int64_t    ray_sock_recv(ray_sock_t s, void* buf, size_t len);
/* Block until s is readable (or hung up).  timeout_ms < 0 = no timeout.
 * Returns 1 readable, 0 timed out, -1 error. */
int        ray_sock_wait_readable(ray_sock_t s, int timeout_ms);
/* Same, but returns -2 when interrupted by a signal (does not retry). */
int        ray_sock_wait_readable_intr(ray_sock_t s, int timeout_ms);
/* Send one byte of TCP urgent (out-of-band) data (raises SIGURG on the peer). */
int        ray_sock_send_oob(ray_sock_t s, char byte);
/* Route this socket's SIGURG (out-of-band arrival) to our process (POSIX). */
void       ray_sock_set_oob_owner(ray_sock_t s);
/* Consume one pending urgent byte on s; returns 1 if present (async-signal-safe). */
int        ray_sock_take_oob(ray_sock_t s);
/* The pending urgent byte on `s`, left pending: 0-255, or -1 when there
 * is none.  Async-signal-safe (recv). */
int        ray_sock_peek_oob(ray_sock_t s);
/* Whether the peer of the connected socket `s` has closed its end (or only
 * shut down its sending side: from here the two read the same) or the
 * connection has failed, consuming nothing: 1 gone, 0 open or not known.
 * Without POLLRDHUP (anywhere but Linux) a close that follows bytes not
 * yet read is seen only once those bytes are read, so it reads as open. */
int        ray_sock_peer_closed(ray_sock_t s);
void       ray_sock_close(ray_sock_t s);
ray_err_t  ray_sock_set_nonblocking(ray_sock_t s);
/* Dead-peer detection for an established TCP connection (#589).
 * budget_ms > 0 turns on kernel keepalive tuned so that a silent peer is
 * declared dead about budget_ms after the last thing it sent: the first
 * probe goes out at budget_ms/2 of idle, then three more at budget_ms/6
 * (whole seconds, at least 1 each — the kernel's granularity — and at
 * most RAY_SOCK_KEEPALIVE_MAX_S each, the largest Linux accepts: from a
 * budget of 65,534,000 ms the first probe waits 32767 s, and from
 * 196,602,000 ms so does each later one).  Keepalive
 * only probes while nothing is in flight, so a live peer that is merely
 * slow to read or to answer is never affected.
 *
 * user_timeout additionally bounds how long sent data may stay
 * unacknowledged (TCP_USER_TIMEOUT on Linux, the nearest equivalent
 * elsewhere).  That also catches a peer that vanishes with our data in
 * flight, but it fires on a live peer that stops reading for budget_ms
 * too (a zero receive window), so it is opt-in only.
 *
 * budget_ms <= 0 turns keepalive off.  An option the platform lacks is
 * skipped.  Every option is tried; returns 0, or -1 if the system refuses
 * any option it has (the others are still set). */
#define RAY_SOCK_KEEPALIVE_MAX_S 32767
int        ray_sock_set_keepalive(ray_sock_t s, int budget_ms, bool user_timeout);
ray_err_t  ray_sock_set_blocking(ray_sock_t s);

/* ===== Link locality =====
 * True when the peer is on this machine: AF_UNIX, IPv4 127/8, IPv6 ::1,
 * or a v4-mapped loopback.  `sa` points at a `struct sockaddr`; it is
 * taken as void* so this header stays free of <sys/socket.h>.  A short
 * or NULL address reads as non-local rather than being trusted.
 *
 * ray_sock_peer_is_local resolves the peer with getpeername and answers
 * false when there is none (unconnected socket, bad fd) — an unknown
 * link must fall back to the conservative default, never to "local". */
bool ray_sock_addr_is_local(const void* sa, size_t salen);
bool ray_sock_peer_is_local(ray_sock_t s);

#endif /* RAY_SOCK_H */
