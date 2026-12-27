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

#ifndef _WIN32
  #define _GNU_SOURCE
#endif

#include "core/sock.h"
#include "core/timer.h"
#include <limits.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#ifdef RAY_OS_WINDOWS
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <fcntl.h>
  #include <netdb.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <unistd.h>
  #ifdef RAY_OS_MACOS
    #include <ifaddrs.h>
    #include <time.h>
  #endif
#endif

/* ===== Socket Implementation ===== */

#ifdef RAY_OS_WINDOWS
/* Winsock must be initialised before the process's first socket call; do it
 * at load time so no entry point (listen, connect, a bare client) can miss
 * it.  Never paired with WSACleanup: process exit releases it. */
__attribute__((constructor)) static void sock_win_startup(void)
{
    WSADATA wsa;
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
}

/* Winsock reports failures through WSAGetLastError(), never errno.  The
 * callers (poll loop, IPC) branch on errno == EINTR / EAGAIN, so mirror the
 * Winsock code into errno after every failed socket call (or a code taken
 * from SO_ERROR). */
static void sock_win_errno_code(int code)
{
    switch (code) {
    case WSAEWOULDBLOCK:  errno = EAGAIN;       break;
    case WSAEINTR:        errno = EINTR;        break;
    case WSAEINPROGRESS:  errno = EINPROGRESS;  break;
    case WSAETIMEDOUT:    errno = ETIMEDOUT;    break;
    case WSAECONNRESET:   errno = ECONNRESET;   break;
    case WSAECONNABORTED: errno = ECONNABORTED; break;
    case WSAECONNREFUSED: errno = ECONNREFUSED; break;
    case WSAENOTCONN:     errno = ENOTCONN;     break;
    case WSAENOTSOCK:     errno = ENOTSOCK;     break;
    case WSAEADDRINUSE:   errno = EADDRINUSE;   break;
    case WSAEINVAL:       errno = EINVAL;       break;
    default:              errno = EIO;          break;
    }
}

static void sock_win_errno(void)
{
    sock_win_errno_code(WSAGetLastError());
}
#endif

#ifdef RAY_OS_MACOS
/* macOS keeps the BSD meaning of SO_REUSEADDR: bind() then compares the
 * exact address only, so a specific address and the wildcard can both
 * listen on one port and split its clients (#2612).  Without the option a
 * bind is refused by anything on the port, the old connections a restarted
 * server leaves behind included.  So the helpers below ask the question
 * Linux answers in the kernel: is a socket that is not a connection bound
 * to an address overlapping ours?  IPv4 and IPv6 alike, each within its
 * own family: an IPv6 listener is IPV6_V6ONLY, so it never overlaps an
 * IPv4 address. */

static uint16_t sock_addr_port(const struct sockaddr* sa)
{
    return ntohs(sa->sa_family == AF_INET6 ? ((const struct sockaddr_in6*)sa)->sin6_port
                                           : ((const struct sockaddr_in*)sa)->sin_port);
}

static socklen_t sock_addr_len(const struct sockaddr* sa)
{
    return (socklen_t)(sa->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6)
                                                 : sizeof(struct sockaddr_in));
}

static bool sock_addr_is_any(const struct sockaddr* sa)
{
    if (sa->sa_family == AF_INET6)
        return IN6_IS_ADDR_UNSPECIFIED(&((const struct sockaddr_in6*)sa)->sin6_addr);
    return ((const struct sockaddr_in*)sa)->sin_addr.s_addr == htonl(INADDR_ANY);
}

/* 1 when such a socket holds exactly the address sa names (its port set
 * by the caller), 0 when none does, -1 when the probe itself failed (errno
 * set).  The probe binds with SO_REUSEADDR, so connections (open or in
 * TIME_WAIT) do not count; an IPv6 probe is IPV6_V6ONLY, so an IPv4
 * listener does not count against it.  A bind refused for any other reason
 * than EADDRINUSE (EADDRNOTAVAIL for an address the host has just lost,
 * say) reads as not held. */
static int sock_addr_held(const struct sockaddr* sa)
{
    int fd = socket(sa->sa_family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (sa->sa_family == AF_INET6)
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes));
    int held = 0;
    if (bind(fd, sa, sock_addr_len(sa)) < 0 && errno == EADDRINUSE)
        held = 1;
    close(fd);
    return held;
}

/* Whether a bind the kernel accepted for the address sa names overlaps
 * another socket's: the wildcard of sa's family for a specific address,
 * every local address of that family for the wildcard.  1 yes, 0 no, -1 on
 * failure (errno set). */
static int sock_bind_overlaps(const struct sockaddr* sa)
{
    int fam = sa->sa_family;
    uint16_t port = sock_addr_port(sa);
    struct sockaddr_storage probe;
    memset(&probe, 0, sizeof(probe));
    if (!sock_addr_is_any(sa)) {
        /* the wildcard of the family, on the same port */
        if (fam == AF_INET6) {
            struct sockaddr_in6* p6 = (struct sockaddr_in6*)&probe;
            p6->sin6_family = AF_INET6;
            p6->sin6_addr   = in6addr_any;
            p6->sin6_port   = htons(port);
        } else {
            struct sockaddr_in* p4 = (struct sockaddr_in*)&probe;
            p4->sin_family      = AF_INET;
            p4->sin_addr.s_addr = htonl(INADDR_ANY);
            p4->sin_port        = htons(port);
        }
        return sock_addr_held((const struct sockaddr*)&probe);
    }

    struct ifaddrs* ifs = NULL;
    if (getifaddrs(&ifs) < 0) return -1;
    int r = 0;
    for (struct ifaddrs* i = ifs; i && r == 0; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != fam) continue;
        /* the interface's address as it is (an IPv6 one with its scope),
         * on our port */
        memset(&probe, 0, sizeof(probe));
        memcpy(&probe, i->ifa_addr, sock_addr_len(i->ifa_addr));
        if (sock_addr_is_any((const struct sockaddr*)&probe)) continue;
        if (fam == AF_INET6) ((struct sockaddr_in6*)&probe)->sin6_port = htons(port);
        else                 ((struct sockaddr_in*)&probe)->sin_port   = htons(port);
        r = sock_addr_held((const struct sockaddr*)&probe);
    }
    int e = errno;
    freeifaddrs(ifs);
    errno = e;
    return r;
}

/* bind() for a listener: refused (EADDRINUSE) while the port is in use on
 * an overlapping address, accepted right after a restart.  The first try
 * has no SO_REUSEADDR, so the kernel refuses every overlap; when it does,
 * and only then, the bind is repeated with the option and the overlap is
 * looked for by hand.  Our own bind comes before the probes, so of two
 * processes racing for overlapping addresses at most one can pass.  Port 0
 * needs none of it: the kernel hands out a port nothing is bound to. */
static int sock_bind_listener(int fd, const struct sockaddr* sa)
{
    socklen_t len = sock_addr_len(sa);
    if (bind(fd, sa, len) == 0) return 0;
    if (errno != EADDRINUSE || sock_addr_port(sa) == 0) return -1;

    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(fd, sa, len) < 0) return -1;

    /* A hit may be another process's probe: the same fallback, run at the
     * same moment for another address of the port, binds the wildcard for
     * microseconds.  A holder that is still there 1, 2 and 3 ms later is
     * one. */
    int r = sock_bind_overlaps(sa);
    for (int i = 0; r > 0 && i < 3; i++) {
        struct timespec ms = { 0, 1000000 };
        nanosleep(&ms, NULL);
        r = sock_bind_overlaps(sa);
    }
    if (r > 0) errno = EADDRINUSE;
    return r == 0 ? 0 : -1;
}
#endif

ray_sock_t ray_sock_listen_at(const char* host, uint16_t port)
{
    /* NULL/empty host keeps the historical INADDR_ANY bind.  A host that
     * does not parse as an address is a loud bind failure — never a
     * silent fallback to all interfaces, which would defeat the point of
     * asking for a confined listener.  A host with a ':' is IPv6. */
    struct sockaddr_storage ss;
    socklen_t sslen;
    memset(&ss, 0, sizeof(ss));
    bool v6 = host && strchr(host, ':');
    if (v6) {
        struct sockaddr_in6* a6 = (struct sockaddr_in6*)&ss;
        if (inet_pton(AF_INET6, host, &a6->sin6_addr) != 1) {
            errno = EINVAL;
            return RAY_INVALID_SOCK;
        }
        a6->sin6_family = AF_INET6;
        a6->sin6_port   = htons(port);
        sslen = (socklen_t)sizeof(*a6);
    } else {
        struct sockaddr_in* a4 = (struct sockaddr_in*)&ss;
        if (host && *host) {
            if (inet_pton(AF_INET, host, &a4->sin_addr) != 1) {
                errno = EINVAL;
                return RAY_INVALID_SOCK;
            }
        } else {
            a4->sin_addr.s_addr = htonl(INADDR_ANY);
        }
        a4->sin_family = AF_INET;
        a4->sin_port   = htons(port);
        sslen = (socklen_t)sizeof(*a4);
    }

    ray_sock_t fd = (ray_sock_t)socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (fd == RAY_INVALID_SOCK) {
#ifdef RAY_OS_WINDOWS
        sock_win_errno();   /* e.g. no IPv6 stack */
#endif
        return RAY_INVALID_SOCK;
    }

    int yes = 1;
    /* An IPv6 address listens on IPv6 alone, "::" too: the systems differ
     * in their default, and IPv4 on the same port stays free for a
     * listener of its own. */
    if (v6) setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&yes, sizeof(yes));
#if defined(RAY_OS_WINDOWS)
    /* Windows SO_REUSEADDR lets a second socket bind a port another one is
     * actively listening on (the bind "steals" it).  The POSIX meaning —
     * rebind right after a restart, but fail while the port is in use — is
     * SO_EXCLUSIVEADDRUSE here (TIME_WAIT never blocks a Windows bind). */
    setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof(yes));
#elif !defined(RAY_OS_MACOS)
    /* Linux: rebind right after a restart, but fail while the port is in
     * use.  macOS needs more than the option: sock_bind_listener. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
#endif

#ifdef RAY_OS_MACOS
    (void)sslen;
    int brc = sock_bind_listener((int)fd, (const struct sockaddr*)&ss);
#else
    int brc = bind(fd, (struct sockaddr*)&ss, sslen);
#endif
    if (brc < 0) {
#ifdef RAY_OS_WINDOWS
        sock_win_errno();   /* e.g. EADDRINUSE for a taken port */
#endif
        ray_sock_close(fd);
        return RAY_INVALID_SOCK;
    }
    if (listen(fd, 128) < 0) {
#ifdef RAY_OS_WINDOWS
        sock_win_errno();
#endif
        ray_sock_close(fd);
        return RAY_INVALID_SOCK;
    }
    return fd;
}

ray_sock_t ray_sock_listen(uint16_t port)
{
    return ray_sock_listen_at(NULL, port);
}

int ray_sock_listen_name(ray_sock_t s, char* host, size_t cap)
{
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof(ss);
    memset(&ss, 0, sizeof(ss));
    if (getsockname(s, (struct sockaddr*)&ss, &len) != 0) return -1;
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in* a4 = (const struct sockaddr_in*)&ss;
        if (host && !inet_ntop(AF_INET, &a4->sin_addr, host, cap)) return -1;
        return ntohs(a4->sin_port);
    }
    if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6* a6 = (const struct sockaddr_in6*)&ss;
        if (host && !inet_ntop(AF_INET6, &a6->sin6_addr, host, cap)) return -1;
        return ntohs(a6->sin6_port);
    }
    return -1;
}

bool ray_sock_split_host(const char* s, size_t len, const char** host,
                         size_t* hlen, size_t* rest)
{
    const char* colon;
    if (len > 0 && s[0] == '[') {
        const char* rb = memchr(s, ']', len);
        if (!rb || (size_t)(rb - s) + 1 >= len || rb[1] != ':') return false;
        *host = s + 1;
        *hlen = (size_t)(rb - s) - 1;
        colon = rb + 1;
    } else {
        colon = memchr(s, ':', len);
        if (!colon) return false;
        *host = s;
        *hlen = (size_t)(colon - s);
    }
    *rest = (size_t)(colon - s) + 1;
    return true;
}

ray_sock_t ray_sock_accept(ray_sock_t srv)
{
    ray_sock_t fd;
    do {
        fd = (ray_sock_t)accept(srv, NULL, NULL);
#ifdef RAY_OS_WINDOWS
        if (fd == RAY_INVALID_SOCK) sock_win_errno();
#endif
    } while (fd == RAY_INVALID_SOCK && errno == EINTR);

    if (fd == RAY_INVALID_SOCK) return RAY_INVALID_SOCK;

    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&yes, sizeof(yes));
    return fd;
}

int ray_sock_set_keepalive(ray_sock_t s, int budget_ms, bool user_timeout)
{
    int on = budget_ms > 0 ? 1 : 0;
    if (setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char*)&on, sizeof(on)) < 0)
        return -1;
    if (!on) return 0;

    /* Linux refuses TCP_KEEPIDLE and TCP_KEEPINTVL above 32767 s, and a
     * refused option would leave the system's value in place (#2587). */
    int idle  = budget_ms / 2000;       /* seconds */
    int intvl = budget_ms / 6000;
    int cnt   = 3;
    if (idle  < 1) idle  = 1;
    if (intvl < 1) intvl = 1;
    if (idle  > RAY_SOCK_KEEPALIVE_MAX_S) idle  = RAY_SOCK_KEEPALIVE_MAX_S;
    if (intvl > RAY_SOCK_KEEPALIVE_MAX_S) intvl = RAY_SOCK_KEEPALIVE_MAX_S;
    /* Every option is tried, and a refused one is reported at the end:
     * one the system refuses leaves the others set. */
    int rc = 0;
#if defined(TCP_KEEPIDLE)
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, (const char*)&idle, sizeof(idle)) < 0) rc = -1;
#elif defined(TCP_KEEPALIVE)            /* macOS spelling */
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPALIVE, (const char*)&idle, sizeof(idle)) < 0) rc = -1;
#endif
#ifdef TCP_KEEPINTVL
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, (const char*)&intvl, sizeof(intvl)) < 0) rc = -1;
#endif
#ifdef TCP_KEEPCNT
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, (const char*)&cnt, sizeof(cnt)) < 0) rc = -1;
#endif

    if (user_timeout) {
#if defined(TCP_USER_TIMEOUT)
        unsigned int ut = (unsigned int)budget_ms;
        if (setsockopt(s, IPPROTO_TCP, TCP_USER_TIMEOUT, (const char*)&ut, sizeof(ut)) < 0) rc = -1;
#elif defined(TCP_RXT_CONNDROPTIME)     /* macOS */
        int ut = budget_ms < 1000 ? 1 : budget_ms / 1000;
        if (setsockopt(s, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, (const char*)&ut, sizeof(ut)) < 0) rc = -1;
#elif defined(TCP_MAXRT)                /* Windows */
        int ut = budget_ms < 1000 ? 1 : budget_ms / 1000;
        if (setsockopt(s, IPPROTO_TCP, TCP_MAXRT, (const char*)&ut, sizeof(ut)) < 0) rc = -1;
#endif
    }
    return rc;
}

/* Connect an already-created socket `fd` to one resolved address.  With
 * timeout_ms > 0 the connect is driven non-blocking + poll (a blocking
 * connect() ignores SO_*TIMEO) and the same budget is then applied as the
 * handshake SO_RCVTIMEO/SO_SNDTIMEO; otherwise it is a plain blocking
 * connect.  Returns 0 on success, -1 on failure with errno set
 * (ETIMEDOUT on a connect timeout). */
static int sock_connect_one(ray_sock_t fd, const struct sockaddr* addr,
                            socklen_t addrlen, int timeout_ms)
{
    if (timeout_ms <= 0) {
        if (connect(fd, addr, addrlen) == 0) return 0;
#ifdef RAY_OS_WINDOWS
        sock_win_errno();   /* callers tell refusal from other failures by errno */
#endif
        return -1;
    }

    ray_sock_set_nonblocking(fd);
    int rc = connect(fd, addr, addrlen);
    if (rc < 0) {
#ifdef RAY_OS_WINDOWS
        int werr = WSAGetLastError();
        int in_progress = (werr == WSAEWOULDBLOCK || werr == WSAEINPROGRESS);
        if (!in_progress) sock_win_errno_code(werr);
#else
        int in_progress = (errno == EINPROGRESS);
#endif
        if (!in_progress) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr;
#ifdef RAY_OS_WINDOWS
        pr = WSAPoll(&pfd, 1, timeout_ms);
#else
        do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR);
#endif
        if (pr == 0) { errno = ETIMEDOUT; return -1; }
        if (pr < 0) {
#ifdef RAY_OS_WINDOWS
            sock_win_errno();
#endif
            return -1;
        }
        /* Writable: harvest the pending connect result via SO_ERROR. */
        int soerr = 0;
        socklen_t soerr_len = sizeof(soerr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&soerr, &soerr_len) < 0
            || soerr != 0) {
#ifdef RAY_OS_WINDOWS
            if (soerr != 0) sock_win_errno_code(soerr);   /* a WSAE* code */
#else
            if (soerr != 0) errno = soerr;
#endif
            return -1;
        }
    }
    ray_sock_set_blocking(fd);

    /* Apply the same budget as the handshake send/recv timeout. */
#ifdef RAY_OS_WINDOWS
    DWORD tv = (DWORD)timeout_ms;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    return 0;
}

ray_sock_t ray_sock_connect(const char* host, uint16_t port, int timeout_ms)
{
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        errno = EHOSTUNREACH;           /* not a refusal, and not a timeout */
        return RAY_INVALID_SOCK;
    }

    /* Try every resolved address in turn, not just the first.  `localhost`
     * commonly resolves to BOTH ::1 (IPv6, often first) and 127.0.0.1; a
     * server bound IPv4-only refuses the ::1 attempt, so we must fall
     * through to the next candidate rather than give up. */
    ray_sock_t fd = RAY_INVALID_SOCK;
    int saved_errno = 0;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = (ray_sock_t)socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == RAY_INVALID_SOCK) { saved_errno = errno; continue; }
        if (sock_connect_one(fd, rp->ai_addr, (socklen_t)rp->ai_addrlen,
                             timeout_ms) == 0)
            break;                          /* connected */
        saved_errno = errno;
        ray_sock_close(fd);
        fd = RAY_INVALID_SOCK;
    }
    freeaddrinfo(res);

    if (fd == RAY_INVALID_SOCK) {
        errno = saved_errno;                /* preserve ETIMEDOUT / refused */
        return RAY_INVALID_SOCK;
    }

    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char*)&yes, sizeof(yes));
    return fd;
}

int64_t ray_sock_send(ray_sock_t s, const void* buf, size_t len)
{
    return ray_sock_send_until(s, buf, len, -1);
}

/* The write loop behind every deadline-bounded send (see sock.h for the
 * contract).  Inline so the socket's own instance below is a direct loop,
 * no slower than one without a deadline when none is given: the clock is
 * read only for a positive deadline. */
static inline int64_t send_until_loop(const ray_send_io_t* io, const uint8_t* p,
                                      size_t len, int64_t deadline_ms)
{
    size_t rem = len;
    while (rem > 0) {
        /* No write starts once the deadline is reached: not the first, not
         * one after a short write, not one after a wait for room. */
        if (deadline_ms > 0 && io->now(io->ctx) >= deadline_ms) {
            errno = ETIMEDOUT;
            return -1;
        }
        int64_t n = io->write(io->ctx, p, rem);
        if (n < 0) {
            /* Interrupted before taking anything: round again, so the
             * deadline above is looked at before the write is retried
             * (no clock read, no wait, for deadline 0 or none). */
            if (errno == EINTR) continue;
            return -1;
        }
        if (n > 0) {
            p   += n;
            rem -= (size_t)n;
            continue;
        }
        /* Nothing fits now.  No deadline: wait for room; deadline 0: fail
         * rather than wait; else wait until the deadline at most (and look
         * at it again before the next write, above). */
        int wait_ms = -1;
        if (deadline_ms == 0) { errno = ETIMEDOUT; return -1; }
        if (deadline_ms > 0) {
            int64_t left = deadline_ms - io->now(io->ctx);
            if (left <= 0) { errno = ETIMEDOUT; return -1; }
            wait_ms = left > INT_MAX ? INT_MAX : (int)left;
        }
        if (io->wait(io->ctx, wait_ms) < 0) return -1;
    }
    return (int64_t)len;
}

int64_t ray_send_until(const ray_send_io_t* io, const void* buf, size_t len,
                       int64_t deadline_ms)
{
    return send_until_loop(io, (const uint8_t*)buf, len, deadline_ms);
}

/* An interrupted send (EINTR) is returned as it is: the loop retries it
 * after its deadline check, never from here. */
static int64_t sock_io_write(void* ctx, const uint8_t* p, size_t len)
{
    ray_sock_t s = *(const ray_sock_t*)ctx;
#ifdef RAY_OS_WINDOWS
    int n = send(s, (const char*)p, (int)len, 0);
    if (n < 0) sock_win_errno();
#else
    ssize_t n = send(s, p, len, MSG_NOSIGNAL);
#endif
    if (n >= 0) return (int64_t)n;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
    return -1;
}

/* Wait for write-readiness; whatever ends the wait, the loop tries again. */
static int sock_io_wait(void* ctx, int wait_ms)
{
    struct pollfd pfd = { .fd = *(const ray_sock_t*)ctx, .events = POLLOUT };
#ifdef RAY_OS_WINDOWS
    WSAPoll(&pfd, 1, wait_ms);
#else
    poll(&pfd, 1, wait_ms);
#endif
    return 0;
}

static int64_t sock_io_now(void* ctx)
{
    (void)ctx;
    return ray_time_now_ms();
}

int64_t ray_sock_send_until(ray_sock_t s, const void* buf, size_t len,
                            int64_t deadline_ms)
{
    const ray_send_io_t io = { sock_io_write, sock_io_wait, sock_io_now, &s };
    return send_until_loop(&io, (const uint8_t*)buf, len, deadline_ms);
}

int64_t ray_sock_recv(ray_sock_t s, void* buf, size_t len)
{
    for (;;) {
#ifdef RAY_OS_WINDOWS
        int n = recv(s, (char*)buf, (int)len, 0);
        if (n < 0) sock_win_errno();
#else
        ssize_t n = recv(s, buf, len, 0);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        return (int64_t)n;   /* 0 = peer closed */
    }
}

int ray_sock_wait_readable(ray_sock_t s, int timeout_ms)
{
    /* Same wait primitive ray_sock_send uses for write-readiness. */
    struct pollfd pfd = { .fd = s, .events = POLLIN };
    for (;;) {
#ifdef RAY_OS_WINDOWS
        int n = WSAPoll(&pfd, 1, timeout_ms);
#else
        int n = poll(&pfd, 1, timeout_ms);
#endif
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return 0;
        return 1;  /* POLLIN/POLLHUP/POLLERR all mean "go recv" */
    }
}

/* Like ray_sock_wait_readable but returns -2 (instead of silently retrying)
 * when the wait is interrupted by a signal.  A blocking IPC client uses this so
 * a SIGINT (Ctrl-C) unblocks it promptly and it can forward a cancel to the
 * server, rather than being stuck in the EINTR-retry loop above. */
int ray_sock_wait_readable_intr(ray_sock_t s, int timeout_ms)
{
    struct pollfd pfd = { .fd = s, .events = POLLIN };
#ifdef RAY_OS_WINDOWS
    int n = WSAPoll(&pfd, 1, timeout_ms);
#else
    int n = poll(&pfd, 1, timeout_ms);
#endif
    if (n < 0) return (errno == EINTR) ? -2 : -1;
    return n == 0 ? 0 : 1;
}

/* Send one byte of TCP urgent (out-of-band) data.  A client uses this to signal
 * a cancel to a server that is busy evaluating and therefore not reading the
 * normal stream: OOB data raises SIGURG on the peer even mid-compute. */
int ray_sock_send_oob(ray_sock_t s, char byte)
{
    return (int)send(s, &byte, 1, MSG_OOB);
}

/* Route SIGURG for out-of-band data on this socket to our process, so a peer's
 * urgent-data cancel raises SIGURG here even while we are busy evaluating and
 * not reading the normal stream.  POSIX only; a no-op elsewhere. */
void ray_sock_set_oob_owner(ray_sock_t s)
{
#ifndef RAY_OS_WINDOWS
    fcntl((int)s, F_SETOWN, getpid());
#else
    (void)s;
#endif
}

/* Consume one pending TCP urgent (out-of-band) byte on a specific socket.
 * Returns 1 if an urgent byte was present (and taken), 0 otherwise.  Used to
 * ask "did THIS connection request a cancel?" — so a cancel from one client
 * can never affect another client's query.  Async-signal-safe (recv). */
int ray_sock_peek_oob(ray_sock_t s)
{
#ifndef RAY_OS_WINDOWS
    unsigned char b;
    return recv((int)s, &b, 1, MSG_OOB | MSG_PEEK) == 1 ? (int)b : -1;
#else
    (void)s;
    return -1;
#endif
}

int ray_sock_take_oob(ray_sock_t s)
{
#ifndef RAY_OS_WINDOWS
    char b;
    return recv((int)s, &b, 1, MSG_OOB) == 1 ? 1 : 0;
#else
    (void)s;
    return 0;
#endif
}

int ray_sock_peer_closed(ray_sock_t s)
{
    struct pollfd pfd = { .fd = s, .events = POLLIN };
#ifdef POLLRDHUP
    pfd.events |= POLLRDHUP;
#endif
#ifdef RAY_OS_WINDOWS
    int n = WSAPoll(&pfd, 1, 0);
#else
    int n = poll(&pfd, 1, 0);
#endif
    if (n <= 0) return 0;
    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return 1;
#ifdef POLLRDHUP
    if (pfd.revents & POLLRDHUP) return 1;
#endif
    if (!(pfd.revents & POLLIN)) return 0;
    /* Readable: an orderly close reads as end of stream, a reset as an
     * error.  Bytes waiting mean the peer was there when it sent them. */
    char b;
#ifdef RAY_OS_WINDOWS
    int r = recv(s, &b, 1, MSG_PEEK);
    if (r == SOCKET_ERROR) return WSAGetLastError() == WSAEWOULDBLOCK ? 0 : 1;
#else
    ssize_t r = recv((int)s, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r < 0) return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : 1;
#endif
    return r == 0 ? 1 : 0;
}

void ray_sock_close(ray_sock_t s)
{
    if (s == RAY_INVALID_SOCK) return;
#ifdef RAY_OS_WINDOWS
    closesocket(s);
#else
    close(s);
#endif
}

ray_err_t ray_sock_set_nonblocking(ray_sock_t s)
{
#ifdef RAY_OS_WINDOWS
    u_long mode = 1;
    if (ioctlsocket(s, FIONBIO, &mode) != 0)
        return RAY_ERR_IO;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return RAY_ERR_IO;
    if (fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0)
        return RAY_ERR_IO;
#endif
    return RAY_OK;
}

ray_err_t ray_sock_set_blocking(ray_sock_t s)
{
#ifdef RAY_OS_WINDOWS
    u_long mode = 0;
    if (ioctlsocket(s, FIONBIO, &mode) != 0)
        return RAY_ERR_IO;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return RAY_ERR_IO;
    if (fcntl(s, F_SETFL, flags & ~O_NONBLOCK) < 0)
        return RAY_ERR_IO;
#endif
    return RAY_OK;
}

/* ===== Link locality ===== */

bool ray_sock_addr_is_local(const void* sa, size_t salen)
{
    /* sa_family_t is not a Win32 type; take the size from the member. */
    if (!sa || salen < sizeof(((const struct sockaddr*)0)->sa_family)) return false;
    const struct sockaddr* a = (const struct sockaddr*)sa;

    switch (a->sa_family) {
#ifndef RAY_OS_WINDOWS
    case AF_UNIX:
        /* Same machine by construction. */
        return true;
#endif
    case AF_INET: {
        if (salen < sizeof(struct sockaddr_in)) return false;
        const struct sockaddr_in* s4 = (const struct sockaddr_in*)sa;
        /* The whole 127/8 block is loopback, not just 127.0.0.1. */
        uint32_t h = ntohl(s4->sin_addr.s_addr);
        return (h >> 24) == 127u;
    }
    case AF_INET6: {
        if (salen < sizeof(struct sockaddr_in6)) return false;
        const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)sa;
        const uint8_t* b = (const uint8_t*)&s6->sin6_addr;
        if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr)) return true;
        /* A dual-stack listener reports a v4 peer as ::ffff:a.b.c.d, so
         * unwrap the mapping before judging it. */
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) return b[12] == 127u;
        return false;
    }
    default:
        return false;
    }
}

bool ray_sock_peer_is_local(ray_sock_t s)
{
    if (s == RAY_INVALID_SOCK) return false;
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof(ss);
    memset(&ss, 0, sizeof(ss));
    if (getpeername((int)s, (struct sockaddr*)&ss, &len) != 0) return false;
    return ray_sock_addr_is_local(&ss, (size_t)len);
}
