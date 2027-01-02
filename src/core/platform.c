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

/* Feature test macros must come before any includes */
#if defined(__linux__)
  #define _GNU_SOURCE                 /* explicit_bzero: ray_secure_zero */
#endif
#if defined(__APPLE__)
  #define __STDC_WANT_LIB_EXT1__ 1    /* memset_s: ray_secure_zero */
#endif

#include "platform.h"

/* ==========================================================================
 * Linux / macOS (POSIX)
 * ========================================================================== */
#include <stdatomic.h>

/* Bytes asked for ahead so far (ray_vm_advise_willneed), process-wide:
 * the pool's trace summary, and tests of the readers that must ask before
 * they read a mapped column they sample. */
static _Atomic(uint64_t) vm_willneed_bytes;
uint64_t ray_vm_willneed_bytes(void) {
    return atomic_load_explicit(&vm_willneed_bytes, memory_order_relaxed);
}

#if defined(RAY_OS_LINUX) || defined(RAY_OS_MACOS)

#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>        /* the failing call's errno, kept by ray_vm_map_file (#1886) */
#include <stdatomic.h>    /* the lazily read page size and read-ahead step */
#if defined(RAY_OS_MACOS)
#include <sys/sysctl.h>   /* sysctlbyname — hw.physicalcpu */
#endif
#if defined(RAY_OS_LINUX)
#include <dirent.h>       /* /sys/block — the read-ahead caps */
#include <link.h>         /* dl_iterate_phdr: the program's segments (ray_vm_advise_program) */
#include <sys/vfs.h>      /* statfs: the program's filesystem (ray_vm_advise_program) */
#include <errno.h>        /* EINTR — ray_os_cgroup_stat_flush */
#include <stdatomic.h>
#include <sys/resource.h> /* getrusage: ray_io_counters */
#include <sched.h>        /* sched_getaffinity: ray_cpu_set_count */
#include <stdint.h>       /* INT64_MAX: the cgroup quota */
#if !defined(RUSAGE_THREAD)
#define RUSAGE_THREAD 1
#endif
#include <sys/syscall.h>  /* SYS_mlock2: ray_vm_lock, past libc's mlock interceptors */
#if !defined(MLOCK_ONFAULT)
#define MLOCK_ONFAULT 1
#endif
#if !defined(MADV_DONTNEED_LOCKED)
#define MADV_DONTNEED_LOCKED 24   /* Linux 5.18 */
#endif
#endif
#include "mem/sys.h"
#include "mem/heap.h"   /* ray_heap_abandon: thread_trampoline */

/* --------------------------------------------------------------------------
 * Virtual memory
 * -------------------------------------------------------------------------- */
void* ray_vm_alloc(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    ray_sys_track_add((int64_t)size);   /* committed RAM */
    return p;
}

void ray_vm_free(void* ptr, size_t size) {
    if (!ptr) return;
    munmap(ptr, size);
    ray_sys_track_sub((int64_t)size);
}

void* ray_vm_reserve(size_t size) {
    void* p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

bool ray_vm_commit(void* ptr, size_t was, size_t n) {
    if (mprotect(ptr, n, PROT_READ | PROT_WRITE) != 0) return false;
    ray_sys_track_add((int64_t)(n - was));
    return true;
}

void ray_vm_unreserve(void* ptr, size_t size, size_t committed) {
    if (!ptr) return;
    munmap(ptr, size);
    ray_sys_track_sub((int64_t)committed);
}

void* ray_vm_map_file(const char* path, size_t* out_size) {
    return ray_vm_map_file_id(path, out_size, NULL);
}

void* ray_vm_map_file_id(const char* path, size_t* out_size, ray_file_id_t* id) {
    if (id) memset(id, 0, sizeof(*id));
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;

    /* A failure leaves errno as the failing call set it (close keeps it),
     * and an empty file leaves it 0, so a caller can name the reason (#1886). */
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return NULL;
    }
    if (id) {
        id->valid = true;
        id->ino = (uint64_t)st.st_ino;
        id->size = (uint64_t)st.st_size;
#if defined(RAY_OS_MACOS)
        id->mtime_ns = (int64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec;
        id->ctime_ns = (int64_t)st.st_ctimespec.tv_sec * 1000000000 + st.st_ctimespec.tv_nsec;
#else
        id->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
        id->ctime_ns = (int64_t)st.st_ctim.tv_sec * 1000000000 + st.st_ctim.tv_nsec;
#endif
    }

    if (st.st_size <= 0) {
        close(fd);
        if (out_size) *out_size = 0;
        errno = 0;
        return NULL;
    }

    size_t len = (size_t)st.st_size;
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    int map_errno = errno;
    close(fd);

    if (p == MAP_FAILED) { errno = map_errno; return NULL; }

    ray_sys_track_file_add((int64_t)len);   /* file-backed mapping */
    if (out_size) *out_size = len;
    return p;
}

void ray_vm_unmap_file(void* ptr, size_t size) {
    if (!ptr) return;
    munmap(ptr, size);
    ray_sys_track_file_sub((int64_t)size);
}

/* Read-only, private map of an already-open fd — the zero-copy parse buffer
 * for CSV / script loads.  Counted in the file-mapping total; the caller
 * still owns the fd (close as before).  Free with ray_vm_unmap_file.
 * Returns NULL on failure (not MAP_FAILED). */
void* ray_vm_map_fd_ro(int fd, size_t size) {
    if (size == 0) return NULL;
    void* p = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

/* A zeroed, writable private mapping with no file behind it, released by
 * ray_vm_unmap_file: an in-memory image that the code mapping files takes
 * as one of its own (a generated column).  Counted in the file-mapping
 * total, which ray_vm_unmap_file debits.  NULL on failure. */
void* ray_vm_map_anon(size_t size) {
    if (size == 0) return NULL;
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

void ray_vm_advise_seq(void* ptr, size_t size) {
    if (ptr) madvise(ptr, size, MADV_SEQUENTIAL);
}

/* Read once, from whichever thread asks first: the threads that race on it
 * all store the same value, relaxed. */
static size_t vm_page_size(void) {
    static _Atomic(size_t) cached = 0;
    size_t pg = atomic_load_explicit(&cached, memory_order_relaxed);
    if (pg == 0) {
        long ps = sysconf(_SC_PAGESIZE);
        pg = (ps > 0) ? (size_t)ps : 4096;
        atomic_store_explicit(&cached, pg, memory_order_relaxed);
    }
    return pg;
}

size_t ray_vm_page_size(void) { return vm_page_size(); }

#if defined(RAY_OS_LINUX)
/* A block device's queue attribute in KiB, -1 when it cannot be read. */
static long vm_queue_kb(const char* dev, const char* attr) {
    char path[320], buf[32];
    snprintf(path, sizeof(path), "/sys/block/%s/queue/%s", dev, attr);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return strtol(buf, NULL, 10);
}
#endif

/* Bytes one WILLNEED is asked for at a time.  Linux reads at most
 * max(read_ahead_kb, max_sectors_kb) of the file's device per call, and a
 * longer step would leave the rest of it unread: so the smallest such cap
 * of the block devices, within [32 KiB, 256 KiB]; 128 KiB, the kernel's
 * default read-ahead, when none can be read or elsewhere. */
static size_t vm_willneed_step(void) {
#if defined(RAY_OS_LINUX)
    static _Atomic(size_t) cached = 0;
    size_t step = atomic_load_explicit(&cached, memory_order_relaxed);
    if (step) return step;
    DIR* d = opendir("/sys/block");
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.') continue;
            long ra = vm_queue_kb(e->d_name, "read_ahead_kb");
            long mx = vm_queue_kb(e->d_name, "max_sectors_kb");
            long cap = ra > mx ? ra : mx;
            if (cap > 0 && (!step || ((size_t)cap << 10) < step)) step = (size_t)cap << 10;
        }
        closedir(d);
    }
    if (!step) step = (size_t)128 << 10;
    if (step < ((size_t)32 << 10)) step = (size_t)32 << 10;
    if (step > ((size_t)256 << 10)) step = (size_t)256 << 10;
    step &= ~(vm_page_size() - 1);
    if (step < vm_page_size()) step = vm_page_size();   /* pages above 32 KiB */
    atomic_store_explicit(&cached, step, memory_order_relaxed);
    return step;
#else
    return (size_t)128 << 10;
#endif
}

void ray_vm_advise_willneed(void* ptr, size_t size) {
    if (!ptr || !size) return;
    atomic_fetch_add_explicit(&vm_willneed_bytes, size, memory_order_relaxed);
    /* madvise wants a page-aligned start.  One WILLNEED reads at most what
     * the device allows per call (vm_willneed_step), so a large range is
     * requested step by step: each call only queues its reads, so the steps
     * are all in flight together. */
    const size_t chunk = vm_willneed_step();
    uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)(vm_page_size() - 1);
    uintptr_t end = (uintptr_t)ptr + size;
    for (; a < end; a += chunk)
        madvise((void*)a, end - a < chunk ? end - a : chunk, MADV_WILLNEED);
}

#if defined(RAY_OS_LINUX)
/* The first object dl_iterate_phdr reports is the program itself: its
 * loadable segments' file bytes, asked step by step (vm_willneed_step). */
static int vm_program_advise(struct dl_phdr_info* info, size_t size, void* ctx) {
    (void)size; (void)ctx;
    const size_t chunk = vm_willneed_step();
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD || !ph->p_filesz) continue;
        uintptr_t a = (uintptr_t)(info->dlpi_addr + ph->p_vaddr) & ~(uintptr_t)(vm_page_size() - 1);
        uintptr_t end = (uintptr_t)(info->dlpi_addr + ph->p_vaddr + ph->p_filesz);
        for (; a < end; a += chunk)
            (void)madvise((void*)a, end - a < chunk ? end - a : chunk, MADV_WILLNEED);
    }
    return 1;
}
#endif

void ray_vm_advise_program(void) {
#if defined(RAY_OS_LINUX)
    static atomic_flag asked = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set(&asked)) return;
    /* Not from squashfs (a snap): its read-ahead decompresses on the
     * calling thread, so the request would read the whole program before
     * it returns.  (An AppImage mounts through squashfuse, a FUSE
     * filesystem, whose read-ahead does not wait.) */
    enum { SQUASHFS_MAGIC_ = 0x73717368 };
    struct statfs fs;
    if (statfs("/proc/self/exe", &fs) == 0 && (unsigned long)fs.f_type == SQUASHFS_MAGIC_)
        return;
    (void)dl_iterate_phdr(vm_program_advise, NULL);
#endif
}


void ray_file_advise_willneed(int fd, int64_t off, int64_t len) {
#if defined(RAY_OS_LINUX)
    if (fd < 0 || off < 0 || len <= 0) return;
    const int64_t chunk = (int64_t)vm_willneed_step();
    for (int64_t end = off + len; off < end; off += chunk)
        (void)posix_fadvise(fd, (off_t)off, (off_t)(end - off < chunk ? end - off : chunk),
                            POSIX_FADV_WILLNEED);
#else
    (void)fd; (void)off; (void)len;
#endif
}

#if defined(__linux__)
/* Writeback requests, served by one thread off the callers' path.  On a
 * device whose writes the block layer throttles (blk-wbt), sync_file_range
 * WRITE over a large range blocks until most of it is submitted, so a
 * caller that only meant to start it (a pass's coordinator, the pool idle
 * behind it) would wait as long as the writing.  A request holds its own
 * descriptor, and the descriptors held here (queued, or handed out by
 * ray_file_writebehind_begin) stay within RAY_FILE_WB_FDS: past it a start
 * is done by the caller, a write-behind not begun.  The thread ends when
 * the queue is empty, and the next request starts another. */
enum { WB_START, WB_END };
typedef struct { int kind, fd; int64_t off, len; } wb_req_t;
#define WB_RING RAY_FILE_WB_FDS
static wb_req_t        wb_ring[WB_RING];
static _Atomic int     wb_fds;             /* descriptors held, <= RAY_FILE_WB_FDS */
static _Atomic int64_t wb_errs;            /* requests whose writeback failed */
static int64_t         wb_head, wb_tail;   /* under wb_mu, as the rest */
static int             wb_cur = -1;        /* the descriptor of the request served */
static bool            wb_running;         /* wb_tid serves the queue */
static bool            wb_ended;           /* wb_tid ended, not joined yet */
static pthread_t       wb_tid;
static pthread_mutex_t wb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  wb_cv = PTHREAD_COND_INITIALIZER;   /* wb_running cleared */
#ifdef DEBUG
static bool wb_test_hold, wb_test_held, wb_test_fail;   /* under wb_mu */
#endif

/* The writeback of `r`, its descriptor left open.  A failure is counted:
 * the waits of an END take the file's pending write error, which a later
 * fsync of the file then does not see. */
static void wb_io(const wb_req_t* r) {
    int rc;
    if (r->kind == WB_START) {
        rc = sync_file_range(r->fd, (off64_t)r->off, (off64_t)r->len, SYNC_FILE_RANGE_WRITE);
    } else {
        rc = sync_file_range(r->fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                          SYNC_FILE_RANGE_WAIT_AFTER);
        (void)posix_fadvise(r->fd, 0, 0, POSIX_FADV_DONTNEED);
    }
#ifdef DEBUG
    pthread_mutex_lock(&wb_mu);
    if (wb_test_fail) rc = -1;
    pthread_mutex_unlock(&wb_mu);
#endif
    if (rc != 0) atomic_fetch_add_explicit(&wb_errs, 1, memory_order_relaxed);
}

/* `n` more descriptors held, if that stays within RAY_FILE_WB_FDS. */
static bool wb_take(int n) {
    int c = atomic_load_explicit(&wb_fds, memory_order_relaxed);
    do {
        if (c + n > RAY_FILE_WB_FDS) return false;
    } while (!atomic_compare_exchange_weak_explicit(&wb_fds, &c, c + n, memory_order_relaxed,
                                                    memory_order_relaxed));
    return true;
}

/* The request served is in wb_cur, and its descriptor is closed under
 * wb_mu: a fork finds it either open and in wb_cur or closed. */
static void* wb_thread(void* arg) {
    (void)arg;
    (void)pthread_setname_np(pthread_self(), "ray-wb");   /* named for tools, and tests */
    pthread_mutex_lock(&wb_mu);
    while (wb_head != wb_tail) {
        wb_req_t r = wb_ring[wb_head % WB_RING];
        wb_head++;
        wb_cur = r.fd;
#ifdef DEBUG
        while (wb_test_hold) {
            wb_test_held = true;
            pthread_cond_broadcast(&wb_cv);
            pthread_cond_wait(&wb_cv, &wb_mu);
        }
        wb_test_held = false;
#endif
        pthread_mutex_unlock(&wb_mu);
        wb_io(&r);
        pthread_mutex_lock(&wb_mu);
        close(r.fd);
        wb_cur = -1;
        atomic_fetch_sub_explicit(&wb_fds, 1, memory_order_relaxed);
    }
    wb_running = false;
    wb_ended = true;
    pthread_cond_broadcast(&wb_cv);
    pthread_mutex_unlock(&wb_mu);
    return NULL;
}

/* Under wb_mu: an ended thread joined (it no longer takes the mutex). */
static void wb_reap(void) {
    if (wb_ended) { (void)pthread_join(wb_tid, NULL); wb_ended = false; }
}

/* Around a fork: the child starts with an empty queue and no thread (it
 * starts its own on its first request); the requests it inherits, queued
 * or being served, are the parent's to serve, and their descriptors are
 * closed.  The forking thread holds the mutex across the fork and the
 * child's copy of it releases it; the condition is made anew: the copied
 * one may count the parent's waiters, and a signal would wait for them
 * forever. */
static void wb_fork_prepare(void) {
    pthread_mutex_lock(&wb_mu);
    wb_reap();   /* an ended thread is gone before the fork */
}
static void wb_fork_parent(void) { pthread_mutex_unlock(&wb_mu); }
static void wb_fork_child(void) {
    int n = (int)(wb_tail - wb_head);
    for (int64_t i = wb_head; i < wb_tail; i++) close(wb_ring[i % WB_RING].fd);
    if (wb_cur >= 0) { close(wb_cur); n++; }
    atomic_fetch_sub_explicit(&wb_fds, n, memory_order_relaxed);
    wb_head = wb_tail = 0;
    wb_cur = -1;
    wb_running = wb_ended = false;
#ifdef DEBUG
    wb_test_held = false;
#endif
    (void)pthread_cond_init(&wb_cv, NULL);
    pthread_mutex_unlock(&wb_mu);
}
/* At exit an ended thread is joined: one that served the last request of
 * the process is otherwise left unjoined (a leak to TSan). */
static void wb_atexit(void) {
    pthread_mutex_lock(&wb_mu);
    wb_reap();
    pthread_mutex_unlock(&wb_mu);
}
static pthread_once_t wb_once = PTHREAD_ONCE_INIT;
static void wb_init(void) {
    (void)pthread_atfork(wb_fork_prepare, wb_fork_parent, wb_fork_child);
    (void)atexit(wb_atexit);
}

/* Queue `r` (its descriptor the queue's from here on), or do it now. */
static void wb_push(wb_req_t r) {
    (void)pthread_once(&wb_once, wb_init);
    pthread_mutex_lock(&wb_mu);
    if (!wb_running) {
        wb_reap();
        wb_running = pthread_create(&wb_tid, NULL, wb_thread, NULL) == 0;
    }
    bool queued = wb_running && wb_tail - wb_head < WB_RING;
    if (queued) { wb_ring[wb_tail % WB_RING] = r; wb_tail++; }
    pthread_mutex_unlock(&wb_mu);
    if (!queued) {
        wb_io(&r);
        close(r.fd);
        atomic_fetch_sub_explicit(&wb_fds, 1, memory_order_relaxed);
    }
}
#endif

void ray_file_writeback_start(int fd, int64_t off, int64_t len) {
#if defined(__linux__)
    if (fd < 0 || off < 0 || len <= 0) return;
    int own = wb_take(1) ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -2;
    if (own >= 0) { wb_push((wb_req_t){ WB_START, own, off, len }); return; }
    if (own == -1) atomic_fetch_sub_explicit(&wb_fds, 1, memory_order_relaxed);
    (void)sync_file_range(fd, (off64_t)off, (off64_t)len, SYNC_FILE_RANGE_WRITE);
#else
    (void)fd; (void)off; (void)len;
#endif
}

int ray_file_writebehind_begin(const char* path) {
#if defined(__linux__)
    if (!wb_take(2)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int own = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
    if (own >= 0) wb_push((wb_req_t){ WB_START, own, 0, 0 });   /* 0: to the end */
    atomic_fetch_sub_explicit(&wb_fds, (fd < 0) + (own < 0), memory_order_relaxed);
    return fd;
#else
    (void)path;
    return -1;
#endif
}

void ray_file_writebehind_end(int fd) {
#if defined(__linux__)
    if (fd >= 0) wb_push((wb_req_t){ WB_END, fd, 0, 0 });
#else
    (void)fd;
#endif
}

int64_t ray_file_writeback_errors(void) {
#if defined(__linux__)
    pthread_mutex_lock(&wb_mu);
    while (wb_running) pthread_cond_wait(&wb_cv, &wb_mu);
    wb_reap();
    pthread_mutex_unlock(&wb_mu);
    return atomic_load_explicit(&wb_errs, memory_order_relaxed);
#else
    return 0;
#endif
}

#ifdef DEBUG
void ray_file_writeback_test_hold(bool on) {
#if defined(__linux__)
    pthread_mutex_lock(&wb_mu);
    wb_test_hold = on;
    pthread_cond_broadcast(&wb_cv);
    pthread_mutex_unlock(&wb_mu);
#else
    (void)on;
#endif
}

void ray_file_writeback_test_wait_held(void) {
#if defined(__linux__)
    pthread_mutex_lock(&wb_mu);
    while (!wb_test_held) pthread_cond_wait(&wb_cv, &wb_mu);
    pthread_mutex_unlock(&wb_mu);
#endif
}

void ray_file_writeback_test_fail(bool on) {
#if defined(__linux__)
    pthread_mutex_lock(&wb_mu);
    wb_test_fail = on;
    pthread_mutex_unlock(&wb_mu);
#else
    (void)on;
#endif
}
#endif

void ray_sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

bool ray_vm_resident(const void* ptr, size_t size) {
    if (!ptr || !size) return true;
    size_t pg = vm_page_size();
    uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)(pg - 1);
    size_t pages = ((uintptr_t)ptr + size - a + pg - 1) / pg;
    size_t samples = pages < 16 ? pages : 16;
    for (size_t i = 0; i < samples; i++) {
        size_t at = samples > 1 ? (pages - 1) * i / (samples - 1) : 0;
#if defined(RAY_OS_MACOS)
        char v = 0;
#else
        unsigned char v = 0;
#endif
        if (mincore((void*)(a + at * pg), pg, &v) != 0 || !(v & 1)) return false;
    }
    return true;
}

size_t ray_vm_resident_end(const void* ptr, size_t size) {
    size_t pg = vm_page_size();
#if defined(RAY_OS_MACOS)
    char vec[4096];
#else
    unsigned char vec[4096];
#endif
    uintptr_t a = (uintptr_t)ptr & ~(uintptr_t)(pg - 1);
    size_t pages = ((uintptr_t)ptr + size - a + pg - 1) / pg;
    for (size_t top = pages; top > 0; ) {
        size_t k = top < sizeof(vec) ? top : sizeof(vec);
        size_t at = top - k;
        if (mincore((void*)(a + at * pg), k * pg, vec) != 0) return size;
        for (size_t i = k; i-- > 0; )
            if (vec[i] & 1) {
                size_t end = (at + i + 1) * pg - ((uintptr_t)ptr - a);
                return end < size ? end : size;
            }
        top = at;
    }
    return 0;
}

void ray_vm_release(void* ptr, size_t size) {
    if (!ptr) return;
#if defined(RAY_OS_MACOS)
    madvise(ptr, size, MADV_FREE);
#else
    madvise(ptr, size, MADV_DONTNEED);
#endif
}

/* The range of free block blk whose pages may go: [*s, *e), empty if none. */
static void vm_block_range(void* blk, size_t bsize,
                           uintptr_t* s_out, uintptr_t* e_out) {
    /* Release only whole pages strictly INSIDE the block, keeping its
     * first page resident: the buddy free-list links (fl_prev/fl_next
     * at offset 0-15) live there and the block stays linked on the
     * freelist after this call.
     *
     * The page size is not always 4096 — macOS arm64 and some aarch64
     * Linux kernels use 16K (or 64K) pages.  Worse, Darwin's madvise
     * rounds an unaligned range OUTWARD (trunc_page(addr),
     * round_page(addr+len)), so the old `blk + 4096` start was rounded
     * back to `blk` on 16K pages and MADV_FREE hit the header page of
     * a linked freelist block; once the kernel reclaimed it, fl_next
     * read back as zero and the next GC freelist walk crashed on a
     * NULL link (issue #240).  Rounding inward to page-aligned bounds
     * makes the kernel's own rounding a no-op on every platform. */
    size_t pg = vm_page_size();
    *s_out = ((uintptr_t)blk + 32 + (pg - 1)) & ~(uintptr_t)(pg - 1);
    *e_out = ((uintptr_t)blk + bsize) & ~(uintptr_t)(pg - 1);
}

void ray_vm_release_block(void* blk, size_t bsize) {
    uintptr_t s, e;
    vm_block_range(blk, bsize, &s, &e);
    if (e > s) ray_vm_release((void*)s, e - s);
}

#if defined(RAY_OS_LINUX)
/* 0 once MADV_DONTNEED_LOCKED (Linux 5.18) is known not to exist here. */
static _Atomic(int) vm_dontneed_locked = 1;
#endif

int ray_vm_release_locked(void* ptr, size_t size) {
#if defined(RAY_OS_LINUX) && defined(SYS_munlock) && defined(SYS_mlock2)
    if (!ptr || size == 0) return 0;
    /* MADV_DONTNEED refuses a locked range; MADV_DONTNEED_LOCKED does not,
     * and the range stays locked. */
    if (atomic_load_explicit(&vm_dontneed_locked, memory_order_relaxed)) {
        if (madvise(ptr, size, MADV_DONTNEED_LOCKED) == 0) return 0;
        if (errno != EINVAL) return -1;
        atomic_store_explicit(&vm_dontneed_locked, 0, memory_order_relaxed);
    }
    /* Before it: unlock, release, lock again — on fault, so nothing comes
     * back in, and the kernel merges the range into its mapping again. */
    if (syscall(SYS_munlock, ptr, size) != 0) return -1;
    madvise(ptr, size, MADV_DONTNEED);
    return syscall(SYS_mlock2, ptr, size, MLOCK_ONFAULT) == 0 ? 0 : 1;
#else
    ray_vm_release(ptr, size);
    return 0;
#endif
}

int ray_vm_release_block_locked(void* blk, size_t bsize) {
    uintptr_t s, e;
    vm_block_range(blk, bsize, &s, &e);
    return e > s ? ray_vm_release_locked((void*)s, e - s) : 0;
}

int ray_vm_release_block_any(void* blk, size_t bsize) {
    uintptr_t s, e;
    vm_block_range(blk, bsize, &s, &e);
    if (e <= s) return 0;
#if defined(RAY_OS_LINUX)
    if (madvise((void*)s, e - s, MADV_DONTNEED) == 0) return 0;
    if (errno != EINVAL) return -1;
    return ray_vm_release_locked((void*)s, e - s);   /* a locked range */
#else
    ray_vm_release((void*)s, e - s);
    return 0;
#endif
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment) {
    size_t total = size + alignment;
    void* mem = mmap(NULL, total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return NULL;

    uintptr_t addr = (uintptr_t)mem;
    uintptr_t aligned = (addr + alignment - 1) & ~(alignment - 1);

    /* Trim leading excess */
    if (aligned > addr)
        munmap(mem, aligned - addr);

    /* Trim trailing excess */
    uintptr_t end = addr + total;
    uintptr_t aligned_end = aligned + size;
    if (end > aligned_end)
        munmap((void*)aligned_end, end - aligned_end);

    /* Count only the KEPT region, so the two trim munmaps above never touch
     * the counter — ray_vm_free(ptr, size) later subtracts the same `size`. */
    ray_sys_track_add((int64_t)size);
    return (void*)aligned;
}

bool ray_vm_hugepage(void* ptr, size_t size) {
#if defined(MADV_HUGEPAGE)
    if (!ptr) return false;
    return madvise(ptr, size, MADV_HUGEPAGE) == 0;
#else
    (void)ptr; (void)size; return false;
#endif
}

#if defined(RAY_OS_LINUX)
/* A transparent huge-page mode file: 1 "[always]" or "[madvise]", 0
 * "[never]", 2 "[inherit]" (the global mode decides), -1 no file or none
 * of these. */
static int vm_thp_mode(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    if (strstr(buf, "[always]") || strstr(buf, "[madvise]")) return 1;
    if (strstr(buf, "[never]")) return 0;
    if (strstr(buf, "[inherit]")) return 2;
    return -1;
}
#endif

/* Linux, read once: the PMD size's own mode,
 * /sys/kernel/mm/transparent_hugepage/hugepages-<size>kB/enabled (Linux 6.8
 * and up), unless it is "inherit"; else the global mode, .../enabled.
 * "[always]" or "[madvise]" grants the pages ray_vm_hugepage advises,
 * "[never]" or a kernel without the files does not (madvise still returns
 * 0 under "never"). */
bool ray_vm_thp_enabled(void) {
#if defined(RAY_OS_LINUX)
    static _Atomic(int) mode = -1;   /* -1 unread, 0 off, 1 on */
    int m = atomic_load_explicit(&mode, memory_order_relaxed);
    if (m < 0) {
        int own = -1;
        size_t pmd = ray_vm_pmd_size();
        if (pmd) {
            char path[128];
            snprintf(path, sizeof(path),
                     "/sys/kernel/mm/transparent_hugepage/hugepages-%zukB/enabled", pmd >> 10);
            own = vm_thp_mode(path);
        }
        if (own == 0 || own == 1) m = own;
        else m = vm_thp_mode("/sys/kernel/mm/transparent_hugepage/enabled") == 1 ? 1 : 0;
        atomic_store_explicit(&mode, m, memory_order_relaxed);
    }
    return m == 1;
#else
    return false;
#endif
}

/* Linux: mlock2(MLOCK_ONFAULT) — only the pages faulted in are locked, as
 * they are faulted.  Called as a raw system call: sanitizer runtimes
 * intercept mlock() and make it a no-op, and an old libc has no mlock2
 * wrapper.  Elsewhere nothing: plain mlock() would fault in and wire the
 * whole range at once. */
bool ray_vm_lock(void* ptr, size_t size) {
#if defined(RAY_OS_LINUX) && defined(SYS_mlock2)
    if (!ptr || size == 0) return false;
    return syscall(SYS_mlock2, ptr, size, MLOCK_ONFAULT) == 0;
#else
    (void)ptr; (void)size; return false;
#endif
}

void ray_vm_unlock(void* ptr, size_t size) {
#if defined(RAY_OS_LINUX) && defined(SYS_munlock)
    if (ptr && size) (void)syscall(SYS_munlock, ptr, size);
#else
    (void)ptr; (void)size;
#endif
}

bool ray_os_has_ipc_lock(void) {
#if defined(RAY_OS_LINUX)
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return false;
    char line[256];
    unsigned long long eff = 0;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "CapEff:", 7) == 0) { eff = strtoull(line + 7, NULL, 16); break; }
    fclose(f);
    return (eff >> 14) & 1;   /* CAP_IPC_LOCK */
#else
    return false;
#endif
}

int64_t ray_vm_locked_bytes(void) {
#if defined(RAY_OS_LINUX)
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    int64_t kb = 0;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "VmLck:", 6) == 0) { kb = strtoll(line + 6, NULL, 10); break; }
    fclose(f);
    return kb * 1024;
#else
    return 0;
#endif
}

void ray_os_raise_memlock(void) {
#if defined(RAY_OS_LINUX)
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0 || rl.rlim_cur >= rl.rlim_max) return;
    rl.rlim_cur = rl.rlim_max;
    (void)setrlimit(RLIMIT_MEMLOCK, &rl);
#endif
}

/* --------------------------------------------------------------------------
 * Threading
 * -------------------------------------------------------------------------- */

/* pthread entry expects void*(*)(void*), but ray_thread_fn is void(*)(void*).
 * Use a small trampoline to bridge the signatures.                          */
typedef struct {
    ray_thread_fn fn;
    void*        arg;
} ray_thread_trampoline_t;

static void* thread_trampoline(void* raw) {
    ray_thread_trampoline_t ctx = *(ray_thread_trampoline_t*)raw;
    /* Free the trampoline struct allocated on the heap. We copied it first
     * so the creating thread can proceed freely.                            */
    ray_sys_free(raw);
    /* Keep SIGURG (the IPC out-of-band cancel signal) off spawned threads so it
     * is only ever delivered to the main thread.  A worker's stack can be
     * nearly full mid-kernel (large per-morsel VLAs in the elementwise ops), and
     * running the signal handler on top of it would overflow the guard page.
     * Workers observe cancellation via the pool's cancel flag, not the signal. */
    sigset_t urg;
    sigemptyset(&urg);
    sigaddset(&urg, SIGURG);
    pthread_sigmask(SIG_BLOCK, &urg, NULL);
    ctx.fn(ctx.arg);
    /* A heap this thread brought up (its first ray_alloc) stays registered
     * after it ends, pools and all: hand it on as an idle heap for the next
     * thread, as a pool worker does, rather than leave it to no owner and
     * counted against the anonymous watermark for the rest of the process.
     * A no-op when the thread never allocated, or already handed it on. */
    ray_heap_abandon();
    return NULL;
}

ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    ray_thread_trampoline_t* ctx = (ray_thread_trampoline_t*)ray_sys_alloc(sizeof(*ctx));
    if (!ctx) return RAY_ERR_OOM;
    ctx->fn  = fn;
    ctx->arg = arg;

    pthread_t pt;
    int rc = pthread_create(&pt, NULL, thread_trampoline, ctx);
    if (rc != 0) {
        ray_sys_free(ctx);
        return RAY_ERR_OOM;
    }
    *t = (ray_thread_t)pt;
    return RAY_OK;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    int rc = pthread_join((pthread_t)t, NULL);
    return (rc == 0) ? RAY_OK : RAY_ERR_IO;
}

bool ray_thread_stack_bounds(uintptr_t* lo, uintptr_t* hi) {
#if defined(RAY_OS_MACOS)
    pthread_t self = pthread_self();
    uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(self);
    size_t size = pthread_get_stacksize_np(self);
    if (!top || !size || size > top) return false;
    *lo = top - size;
    *hi = top;
    return true;
#else
    /* The main thread's size is its RLIMIT_STACK, as the kernel grows it. */
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return false;
    void* addr = NULL;
    size_t size = 0;
    int rc = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0 || !addr || !size) return false;
    *lo = (uintptr_t)addr;
    *hi = (uintptr_t)addr + size;
    return true;
#endif
}

uint32_t ray_thread_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1;
}

/* The CPUs this process may run on: its affinity mask on Linux, which
 * taskset, a cgroup cpuset or docker --cpuset-cpus may narrow below the
 * online count; the online count elsewhere.  The mask read is the calling
 * thread's: the process's, unless an embedding application narrowed the
 * thread that first uses the pool (whose workers then inherit it). */
/* Test hook: a mask buffer below this many bytes fails as a kernel whose
 * mask is wider than the buffer fails it (EINVAL); 0 = none. */
static size_t g_cpu_set_test_min;
void ray_cpu_set_test_min_bytes(size_t n) { g_cpu_set_test_min = n; }

uint32_t ray_cpu_set_count(void) {
#if defined(RAY_OS_LINUX)
    /* A kernel built for more CPUs than a cpu_set_t holds (1024) rejects
     * the fixed buffer with EINVAL however few CPUs the process may use:
     * retry with a larger one. */
    for (size_t sz = sizeof(cpu_set_t); sz <= ((size_t)1 << 20); sz *= 2) {
        cpu_set_t* set = (cpu_set_t*)ray_sys_alloc(sz);
        if (!set) break;
        memset(set, 0, sz);
        int rc, err = EINVAL;
        if (sz < g_cpu_set_test_min) rc = -1;
        else { rc = sched_getaffinity(0, sz, set); err = errno; }
        int n = rc == 0 ? CPU_COUNT_S(sz, set) : 0;
        ray_sys_free(set);
        if (rc == 0) { if (n > 0) return (uint32_t)n; break; }
        if (err != EINVAL) break;
    }
#endif
    return ray_thread_count();
}

/* The topology the CPU placement and the core count read: the core of a
 * logical CPU as (package << 16) | core_id from sysfs, -1 when it cannot
 * be read.  Test hook: a root the sysfs paths are taken under (NULL: the
 * real one). */
#if !defined(RAY_OS_MACOS)
static const char* g_topo_test_root;
#endif
#if defined(RAY_OS_LINUX)
static _Atomic(int) g_topo_state;          /* 0 unread, 1 reading, 2 read */
static int32_t g_topo_core[CPU_SETSIZE];   /* the core of each CPU, -1 unknown */
#endif
void ray_cpu_topology_test_root(const char* dir) {
#if !defined(RAY_OS_MACOS)
    g_topo_test_root = dir;
#else
    (void)dir;
#endif
#if defined(RAY_OS_LINUX)
    atomic_store_explicit(&g_topo_state, 0, memory_order_release);   /* read again */
#endif
}

#if !defined(RAY_OS_MACOS)
static long topo_core_key(uint32_t cpu) {
    const char* root = g_topo_test_root ? g_topo_test_root : "";
    char path[1100];
    long core = -1, pkg = 0;
    FILE* f;
    snprintf(path, sizeof(path), "%s/sys/devices/system/cpu/cpu%u/topology/core_id", root, cpu);
    f = fopen(path, "r");
    if (!f) return -1;
    if (fscanf(f, "%ld", &core) != 1) core = -1;
    fclose(f);
    if (core < 0) return -1;
    snprintf(path, sizeof(path), "%s/sys/devices/system/cpu/cpu%u/topology/physical_package_id", root, cpu);
    f = fopen(path, "r");
    if (f) { if (fscanf(f, "%ld", &pkg) != 1 || pkg < 0) pkg = 0; fclose(f); }
    return (long)(((uint32_t)pkg << 16) | ((uint32_t)core & 0xFFFF));
}
#endif

#if defined(RAY_OS_LINUX)
/* The cores of every CPU a cpu_set_t names, read once (the workers of a
 * pool start together: one reads, the others wait). */
static const int32_t* topo_cores(void) {
    int st = atomic_load_explicit(&g_topo_state, memory_order_acquire);
    if (st == 2) return g_topo_core;
    int zero = 0;
    if (st == 0 && atomic_compare_exchange_strong_explicit(&g_topo_state, &zero, 1,
                                                           memory_order_acq_rel, memory_order_acquire)) {
        for (int c = 0; c < CPU_SETSIZE; c++) g_topo_core[c] = (int32_t)topo_core_key((uint32_t)c);
        atomic_store_explicit(&g_topo_state, 2, memory_order_release);
        return g_topo_core;
    }
    while (atomic_load_explicit(&g_topo_state, memory_order_acquire) != 2) sched_yield();
    return g_topo_core;
}
#endif

int ray_thread_start_at(uint32_t k, uint32_t n) {
#if defined(RAY_OS_LINUX)
    /* A kernel built for more CPUs than a cpu_set_t holds refuses the
     * fixed mask: the thread is left where it is. */
    cpu_set_t mask, one;
    if (n == 0 || sched_getaffinity(0, sizeof(mask), &mask) != 0) return -1;
    int cnt = CPU_COUNT(&mask);
    if (cnt < 2) return -1;
    /* The mask's CPUs one per core first, cores in order, then the other
     * siblings: SMT siblings are often numbered j and j+N, and positions
     * over the logical order would put two threads on one core while
     * others stay idle.  A CPU whose core is unknown counts as a core. */
    const int32_t* core = topo_cores();
    int16_t order[CPU_SETSIZE];
    int32_t firsts[CPU_SETSIZE];
    int m = 0, len = 0;
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (!CPU_ISSET(c, &mask)) continue;
        bool first = true;
        if (core[c] >= 0)
            for (int i = 0; i < m && first; i++) first = firsts[i] != core[c];
        if (!first) continue;
        if (core[c] >= 0) firsts[m] = core[c];
        else firsts[m] = -1;
        m++;
        order[len++] = (int16_t)c;
    }
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (!CPU_ISSET(c, &mask)) continue;
        bool taken = false;
        for (int i = 0; i < m && !taken; i++) taken = order[i] == c;
        if (!taken) order[len++] = (int16_t)c;
    }
    /* up to one thread a core: spread over the cores; more: every core,
     * then the siblings */
    int at = (uint32_t)m >= n ? (int)((uint64_t)k * (uint64_t)m / n % (uint64_t)m)
                              : (int)(k % (uint32_t)len);
    int c = order[at];
    CPU_ZERO(&one);
    CPU_SET(c, &one);
    if (sched_setaffinity(0, sizeof(one), &one) != 0) return -1;
    (void)sched_setaffinity(0, sizeof(mask), &mask);
    return c;
#else
    (void)k; (void)n;
    return -1;
#endif
}

/* Physical cores (SMT siblings collapsed).  The worker pool's kernels are
 * memory-bound; two hyperthreads sharing one core's load/store machinery
 * only add contention (measured: the full ClickBench suite runs ~11%
 * SLOWER with 32 SMT threads than with the 16 physical cores on a 5950X).
 * Counts unique (package, core) pairs from sysfs; any read failure falls
 * back to the logical count so exotic systems keep the old behavior. */
uint32_t ray_physical_core_count(void) {
#if defined(RAY_OS_MACOS)
    int phys = 0;
    size_t len = sizeof(phys);
    if (sysctlbyname("hw.physicalcpu", &phys, &len, NULL, 0) == 0 && phys > 0)
        return (uint32_t)phys;
    return ray_thread_count();
#else
    uint32_t logical = ray_thread_count();
    /* (package_id << 16) | core_id per cpu; count distinct values. */
    enum { MAX_IDS = 4096 };
    uint32_t seen[MAX_IDS];
    uint32_t n_seen = 0;
    for (uint32_t cpu = 0; cpu < logical && cpu < MAX_IDS; cpu++) {
        long key = topo_core_key(cpu);
        if (key < 0) return logical;         /* no topology → fall back */
        uint32_t id = (uint32_t)key;
        uint32_t j = 0;
        while (j < n_seen && seen[j] != id) j++;
        if (j == n_seen) seen[n_seen++] = id;
    }
    return n_seen > 0 ? n_seen : logical;
#endif
}

/* Total last-level cache capacity across every LLC instance, in bytes.
 * Replicated per-task state (dense group slabs) stops scaling the moment
 * its total footprint leaves the LLC: a 100k-group sum measured 6 ms with
 * 8 slabs (26 MB, inside a 33 MB L3) and 21 ms with 28 slabs (92 MB) on the
 * same 28-thread pool.  Callers bound such replication by this figure.
 *
 * Linux reads sysfs: the highest-level unified cache of cpu0 gives the
 * per-instance size, and its shared_cpu_list gives the instance width, so
 * multi-die parts (one LLC per die) report the sum of every die's LLC.
 * Falls back to sysconf's L3 (then L2) size; 0 when nothing is known. */
#if defined(RAY_OS_LINUX)
static uint32_t cache_cpu_list_count(const char* list) {
    /* "0-27" / "0-3,8-11" / "5" → number of CPUs named. */
    uint32_t n = 0;
    const char* p = list;
    while (*p) {
        char* end;
        long lo = strtol(p, &end, 10);
        if (end == p) break;
        long hi = lo;
        p = end;
        if (*p == '-') { hi = strtol(p + 1, &end, 10); if (end == p + 1) break; p = end; }
        if (hi >= lo) n += (uint32_t)(hi - lo + 1);
        while (*p == ',' || *p == ' ' || *p == '\n') p++;
    }
    return n;
}
static uint64_t cache_sysfs_llc_bytes(void) {
    uint64_t best = 0; long best_level = 0;
    uint32_t logical = ray_thread_count();
    for (int index = 0; index < 8; index++) {
        char path[128], buf[256];
        FILE* f;
        long level = 0;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu0/cache/index%d/level", index);
        f = fopen(path, "r");
        if (!f) break;
        if (fscanf(f, "%ld", &level) != 1) level = 0;
        fclose(f);
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu0/cache/index%d/type", index);
        f = fopen(path, "r");
        if (!f) continue;
        buf[0] = 0;
        if (!fgets(buf, sizeof(buf), f)) buf[0] = 0;
        fclose(f);
        if (strncmp(buf, "Unified", 7) != 0 || level <= best_level) continue;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu0/cache/index%d/size", index);
        f = fopen(path, "r");
        if (!f) continue;
        buf[0] = 0;
        if (!fgets(buf, sizeof(buf), f)) buf[0] = 0;
        fclose(f);
        char* unit = NULL;
        unsigned long long size = strtoull(buf, &unit, 10);
        if (unit && (*unit == 'K' || *unit == 'k')) size <<= 10;
        else if (unit && (*unit == 'M' || *unit == 'm')) size <<= 20;
        if (size == 0) continue;
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu0/cache/index%d/shared_cpu_list", index);
        f = fopen(path, "r");
        uint32_t width = 0;
        if (f) {
            buf[0] = 0;
            if (fgets(buf, sizeof(buf), f)) width = cache_cpu_list_count(buf);
            fclose(f);
        }
        uint32_t instances = width > 0 && logical > width ? (logical + width - 1) / width : 1;
        best = (uint64_t)size * instances;
        best_level = level;
    }
    return best;
}
#endif

/* --------------------------------------------------------------------------
 * Container memory limit (Linux cgroups)
 *
 * A process limited below host RAM (`docker run --memory`, `systemd-run -p
 * MemoryMax=`) is OOM-killed by its cgroup long before sysconf's physical
 * RAM figure is reached, so the heap's spill threshold must see that limit
 * (issue #688).  cgroup v2 publishes it as memory.max ("max" = unlimited)
 * under the cgroup named by /proc/self/cgroup; v1 as memory.limit_in_bytes
 * under the memory controller mount, where "unlimited" is LLONG_MAX rounded
 * down to a page.  A limit may sit on an ancestor (a slice above the scope),
 * so every directory up to the mount root is read and the smallest wins.
 * Inside a cgroup namespace the reported path is "/" and the root files are
 * the container's own, which the same walk covers.
 * -------------------------------------------------------------------------- */
#if defined(RAY_OS_LINUX)
/* One cgroup limit file → bytes, or 0 when missing, unreadable or unlimited. */
static int64_t cgroup_read_limit(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    char buf[64];
    buf[0] = 0;
    if (!fgets(buf, sizeof(buf), f)) buf[0] = 0;
    fclose(f);
    if (strncmp(buf, "max", 3) == 0) return 0;
    char* end = NULL;
    unsigned long long v = strtoull(buf, &end, 10);
    if (end == buf || v == 0 || v >= (1ULL << 62)) return 0;   /* v1 "unlimited" ~ 2^63 */
    return (int64_t)v;
}

/* Smallest limit found in `root`/`cgpath`/`file` and every ancestor; the
 * directory that sets it into at[512] when at is not NULL. */
static int64_t cgroup_walk_limit(const char* root, const char* cgpath, const char* file,
                                 char* at) {
    char dir[512];
    if (snprintf(dir, sizeof(dir), "%s%s", root, cgpath) >= (int)sizeof(dir)) return 0;
    size_t rootlen = strlen(root);
    int64_t limit = 0;
    for (;;) {
        char path[640];
        snprintf(path, sizeof(path), "%s/%s", dir, file);
        int64_t v = cgroup_read_limit(path);
        if (v > 0 && (limit == 0 || v < limit)) {
            limit = v;
            if (at) memcpy(at, dir, sizeof(dir));
        }
        if (strlen(dir) <= rootlen) break;              /* mount root checked */
        char* slash = strrchr(dir, '/');
        if (!slash || (size_t)(slash - dir) < rootlen) break;
        *slash = 0;                                      /* parent directory */
    }
    return limit;
}

/* True when the comma-separated controller list names "memory". */
static bool cgroup_has_memory(const char* ctrls) {
    while (*ctrls) {
        size_t n = strcspn(ctrls, ",");
        if (n == 6 && strncmp(ctrls, "memory", 6) == 0) return true;
        ctrls += n;
        if (*ctrls == ',') ctrls++;
    }
    return false;
}

/* The smallest limit, and into dir[n] (when not NULL) the directory of the
 * cgroup that sets it — at most 511 bytes, as the walk's own. */
static int64_t cgroup_mem_limit(char* dir, size_t n) {
    FILE* f = fopen("/proc/self/cgroup", "r");
    if (!f) return 0;
    int64_t limit = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        /* "<hierarchy>:<controllers>:<path>" — v2 is "0::/path". */
        char* c1 = strchr(line, ':');
        char* c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c2) continue;
        *c2 = 0;
        const char* ctrls = c1 + 1;
        char* cgpath = c2 + 1;
        cgpath[strcspn(cgpath, "\n")] = 0;
        if (strcmp(cgpath, "/") == 0) cgpath[0] = 0;
        char at[512];
        int64_t v;
        if (*ctrls == 0)
            v = cgroup_walk_limit("/sys/fs/cgroup", cgpath, "memory.max", at);
        else if (cgroup_has_memory(ctrls))
            v = cgroup_walk_limit("/sys/fs/cgroup/memory", cgpath, "memory.limit_in_bytes", at);
        else
            continue;
        if (v > 0 && (limit == 0 || v < limit)) {
            limit = v;
            if (dir && snprintf(dir, n, "%s", at) >= (int)n) dir[0] = 0;
        }
    }
    fclose(f);
    return limit;
}

int64_t ray_os_cgroup_mem_limit(void) {
    return cgroup_mem_limit(NULL, 0);
}

/* CPU quota (docker --cpus, systemd CPUQuota=): the CPU time a cgroup may
 * use per period, as v2 cpu.max "QUOTA PERIOD" ("max" = none) or v1
 * cpu.cfs_quota_us (-1 = none) over cpu.cfs_period_us, in millicpus.  A
 * quota does not narrow the affinity mask, so a pool sized to the mask
 * would run more threads than the quota lets run and be throttled. */
static int64_t cgroup_cpu_read(const char* dir, bool v2) {
    char path[640], buf[64];
    long long q = 0, per = 0;
    if (v2) {
        snprintf(path, sizeof(path), "%s/cpu.max", dir);
        FILE* f = fopen(path, "r");
        if (!f) return 0;
        buf[0] = 0;
        if (!fgets(buf, sizeof(buf), f)) buf[0] = 0;
        fclose(f);
        if (strncmp(buf, "max", 3) == 0 || sscanf(buf, "%lld %lld", &q, &per) != 2) return 0;
    } else {
        snprintf(path, sizeof(path), "%s/cpu.cfs_quota_us", dir);
        FILE* f = fopen(path, "r");
        if (!f) return 0;
        if (fscanf(f, "%lld", &q) != 1) q = 0;
        fclose(f);
        snprintf(path, sizeof(path), "%s/cpu.cfs_period_us", dir);
        f = fopen(path, "r");
        if (!f) return 0;
        if (fscanf(f, "%lld", &per) != 1) per = 0;
        fclose(f);
    }
    if (q <= 0 || per <= 0 || q > (long long)(INT64_MAX / 1000) - per) return 0;
    return (int64_t)((q * 1000 + per - 1) / per);
}

/* Test hook: a directory /proc/self/{cgroup,mountinfo} and the cgroup
 * files of the quota reader are taken from (NULL: the real ones). */
static const char* g_cg_test_root;
void ray_os_cgroup_test_root(const char* dir) { g_cg_test_root = dir; }

static void cg_path(char* out, size_t n, const char* p) {
    snprintf(out, n, "%s%s", g_cg_test_root ? g_cg_test_root : "", p);
}

/* Smallest quota over `root`/`cgpath` and every ancestor up to `root`, as
 * the memory limit walk above. */
static int64_t cgroup_cpu_walk(const char* root, const char* cgpath, bool v2) {
    char dir[512];
    if (snprintf(dir, sizeof(dir), "%s%s", root, cgpath) >= (int)sizeof(dir)) return 0;
    size_t rootlen = strlen(root);
    int64_t m = 0;
    for (;;) {
        int64_t v = cgroup_cpu_read(dir, v2);
        if (v > 0 && (m == 0 || v < m)) m = v;
        if (strlen(dir) <= rootlen) break;
        char* slash = strrchr(dir, '/');
        if (!slash || (size_t)(slash - dir) < rootlen) break;
        *slash = 0;
    }
    return m;
}

/* True when the comma-separated list names `want`. */
static bool cgroup_list_has(const char* list, const char* want) {
    size_t wl = strlen(want);
    while (*list) {
        size_t n = strcspn(list, ",");
        if (n == wl && strncmp(list, want, n) == 0) return true;
        list += n;
        if (*list == ',') list++;
    }
    return false;
}

/* mountinfo escapes space, tab, newline and backslash as \ooo */
static void cg_unescape(char* s) {
    char* o = s;
    for (char* p = s; *p; p++) {
        if (p[0] == '\\' && p[1] >= '0' && p[1] <= '3' && p[2] >= '0' && p[2] <= '7' &&
            p[3] >= '0' && p[3] <= '7') {
            *o++ = (char)((p[1] - '0') * 64 + (p[2] - '0') * 8 + (p[3] - '0'));
            p += 3;
        } else {
            *o++ = *p;
        }
    }
    *o = 0;
}

/* One mount of a cgroup hierarchy from a /proc/self/mountinfo line: the
 * v2 one (`ctrl` NULL), or the v1 one whose super options name `ctrl`.
 * Its mount point, and the path in the hierarchy the mount shows (its
 * root: "/" unless a subtree was mounted).  The line is consumed. */
static bool cgroup_mount_line(char* line, const char* ctrl, char** mnt, char** root) {
    /* "ID PARENT MAJ:MIN ROOT MOUNTPOINT OPTS [OPTIONAL...] - FSTYPE SOURCE SUPEROPTS" */
    line[strcspn(line, "\n")] = 0;
    char* sep = strstr(line, " - ");
    if (!sep) return false;
    *sep = 0;
    char* f_root = NULL; char* f_mnt = NULL;
    char* save = NULL;
    int i = 0;
    for (char* t = strtok_r(line, " ", &save); t; t = strtok_r(NULL, " ", &save), i++) {
        if (i == 3) f_root = t;
        else if (i == 4) { f_mnt = t; break; }
    }
    if (!f_root || !f_mnt) return false;
    char* fstype = strtok_r(sep + 3, " ", &save);
    char* source = fstype ? strtok_r(NULL, " ", &save) : NULL;
    char* super = source ? strtok_r(NULL, " ", &save) : NULL;
    if (!fstype) return false;
    if (ctrl ? !(strcmp(fstype, "cgroup") == 0 && super && cgroup_list_has(super, ctrl))
             : strcmp(fstype, "cgroup2") != 0)
        return false;
    cg_unescape(f_root);
    cg_unescape(f_mnt);
    *mnt = f_mnt;
    *root = f_root;
    return true;
}

/* The quota of a membership path `cgpath` ("" for the root) of the v2
 * hierarchy (`ctrl` NULL) or the v1 one carrying `ctrl`.  Every mount of
 * the hierarchy whose subtree holds the membership is a view of it: the
 * membership is translated through the view's root to its directory under
 * the mount point, and the cgroup and its ancestors visible there (up to
 * the mount point) are read.  The tightest quota of all views counts, as
 * each shows a part of the same ancestry.  Without mountinfo, or with no
 * mount of the hierarchy listed, the conventional mounts. */
static int64_t cgroup_cpu_member(const char* ctrl, const char* v1list, const char* cgpath) {
    char path[600], base[600];
    cg_path(path, sizeof(path), "/proc/self/mountinfo");
    FILE* f = fopen(path, "r");
    bool listed = false;
    int64_t m = 0;
    if (f) {
        char line[2048];
        while (fgets(line, sizeof(line), f)) {
            char* mnt; char* root;
            if (!cgroup_mount_line(line, ctrl, &mnt, &root)) continue;
            listed = true;
            const char* rel = cgpath;
            if (strcmp(root, "/") != 0) {
                size_t rl = strlen(root);
                if (strncmp(cgpath, root, rl) != 0 || (cgpath[rl] != 0 && cgpath[rl] != '/'))
                    continue;   /* the membership is outside this view */
                rel = cgpath + rl;
            }
            cg_path(base, sizeof(base), mnt);
            int64_t v = cgroup_cpu_walk(base, rel, ctrl == NULL);
            if (v > 0 && (m == 0 || v < m)) m = v;
        }
        fclose(f);
    }
    if (listed) return m;
    if (!ctrl) {
        cg_path(base, sizeof(base), "/sys/fs/cgroup");
        return cgroup_cpu_walk(base, cgpath, true);
    }
    /* v1 mounts the controller as the directory named by its list
     * ("cpu,cpuacct"), usually with a "cpu" link to it */
    char dir[300];
    snprintf(dir, sizeof(dir), "/sys/fs/cgroup/%s", v1list);
    cg_path(base, sizeof(base), dir);
    int64_t v = cgroup_cpu_walk(base, cgpath, false);
    if (!v) {
        cg_path(base, sizeof(base), "/sys/fs/cgroup/cpu");
        v = cgroup_cpu_walk(base, cgpath, false);
    }
    return v;
}

int64_t ray_os_cgroup_cpu_quota(void) {
    char path[600];
    cg_path(path, sizeof(path), "/proc/self/cgroup");
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    int64_t m = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char* c1 = strchr(line, ':');
        char* c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c2) continue;
        *c2 = 0;
        const char* ctrls = c1 + 1;
        char* cgpath = c2 + 1;
        cgpath[strcspn(cgpath, "\n")] = 0;
        if (strcmp(cgpath, "/") == 0) cgpath[0] = 0;
        int64_t v = 0;
        if (*ctrls == 0) v = cgroup_cpu_member(NULL, NULL, cgpath);
        else if (cgroup_list_has(ctrls, "cpu")) v = cgroup_cpu_member("cpu", ctrls, cgpath);
        if (v > 0 && (m == 0 || v < m)) m = v;
    }
    fclose(f);
    return m;
}

bool ray_os_cgroup_mem_dir(char* buf, size_t n) {
    if (n) buf[0] = 0;
    return n && cgroup_mem_limit(buf, n) > 0 && buf[0];
}

bool ray_os_cgroup_stat_flush(const char* cg) {
    char path[600], buf[256];
    if (!cg || !*cg) return false;
    snprintf(path, sizeof(path), "%s/memory.stat", cg);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t r;
    do r = read(fd, buf, sizeof(buf)); while (r < 0 && errno == EINTR);
    close(fd);
    return r > 0;
}
#else
int64_t ray_os_cgroup_mem_limit(void) { return 0; }
int64_t ray_os_cgroup_cpu_quota(void) { return 0; }
void    ray_os_cgroup_test_root(const char* dir) { (void)dir; }
bool    ray_os_cgroup_mem_dir(char* buf, size_t n) { if (n) buf[0] = 0; return false; }
bool    ray_os_cgroup_stat_flush(const char* cg) { (void)cg; return false; }
#endif

static uint64_t cache_llc_probe(void) {
    static uint64_t cached = UINT64_MAX;
    if (cached != UINT64_MAX) return cached;
    uint64_t bytes = 0;
#if defined(RAY_OS_MACOS)
    uint64_t v = 0; size_t len = sizeof(v);
    if (sysctlbyname("hw.l3cachesize", &v, &len, NULL, 0) == 0 && v > 0) bytes = v;
    else {
        /* No L3 (recent ARM desktop parts): the per-cluster L2 is the last level.
         * Sum every cluster's L2 from the perflevel topology. */
        for (int level = 0; level < 2 && bytes < UINT64_MAX / 2; level++) {
            char name[64];
            uint64_t l2 = 0; int cpus = 0, per_l2 = 0;
            size_t l2_len = sizeof(l2), cpus_len = sizeof(cpus), per_len = sizeof(per_l2);
            snprintf(name, sizeof(name), "hw.perflevel%d.l2cachesize", level);
            if (sysctlbyname(name, &l2, &l2_len, NULL, 0) != 0 || l2 == 0) break;
            snprintf(name, sizeof(name), "hw.perflevel%d.physicalcpu", level);
            if (sysctlbyname(name, &cpus, &cpus_len, NULL, 0) != 0 || cpus <= 0) cpus = 1;
            snprintf(name, sizeof(name), "hw.perflevel%d.cpusperl2", level);
            if (sysctlbyname(name, &per_l2, &per_len, NULL, 0) != 0 || per_l2 <= 0) per_l2 = cpus;
            bytes += l2 * (uint64_t)((cpus + per_l2 - 1) / per_l2);
        }
        if (bytes == 0) {
            len = sizeof(v);
            if (sysctlbyname("hw.l2cachesize", &v, &len, NULL, 0) == 0) bytes = v;
        }
    }
#elif defined(RAY_OS_LINUX)
    bytes = cache_sysfs_llc_bytes();
    if (bytes == 0) {
#if defined(_SC_LEVEL3_CACHE_SIZE)
        long l3 = sysconf(_SC_LEVEL3_CACHE_SIZE);
        if (l3 > 0) bytes = (uint64_t)l3;
#endif
    }
    if (bytes == 0) {
#if defined(_SC_LEVEL2_CACHE_SIZE)
        long l2 = sysconf(_SC_LEVEL2_CACHE_SIZE);
        if (l2 > 0) bytes = (uint64_t)l2 * ray_physical_core_count();
#endif
    }
#endif
    cached = bytes;
    return bytes;
}

/* --------------------------------------------------------------------------
 * Semaphore
 * -------------------------------------------------------------------------- */
#if defined(RAY_OS_MACOS)

ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = dispatch_semaphore_create((long)initial_value);
    return (*s) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    /* dispatch_semaphore is ARC-managed on modern macOS; explicit release for
     * non-ARC builds (our C code).                                           */
    if (*s) dispatch_release(*s);
    *s = NULL;
}

void ray_sem_wait(ray_sem_t* s) {
    dispatch_semaphore_wait(*s, DISPATCH_TIME_FOREVER);
}

void ray_sem_signal(ray_sem_t* s) {
    dispatch_semaphore_signal(*s);
}

#else /* Linux */

ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    return (sem_init(s, 0, initial_value) == 0) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    sem_destroy(s);
}

void ray_sem_wait(ray_sem_t* s) {
    while (sem_wait(s) != 0) { /* retry on EINTR */ }
}

void ray_sem_signal(ray_sem_t* s) {
    sem_post(s);
}

#endif /* macOS vs Linux semaphore */

#if defined(RAY_OS_LINUX)
#include <linux/futex.h>
void ray_word_wait(_Atomic(uint32_t)* w, uint32_t v) {
    (void)syscall(SYS_futex, (uint32_t*)w, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
}

void ray_word_wake(_Atomic(uint32_t)* w, uint32_t n) {
    if (n > INT32_MAX) n = INT32_MAX;
    (void)syscall(SYS_futex, (uint32_t*)w, FUTEX_WAKE_PRIVATE, (int)n, NULL, NULL, 0);
}
#endif

/* ==========================================================================
 * Windows
 * ========================================================================== */
#elif defined(RAY_OS_WINDOWS)

#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>      /* _get_osfhandle */
#include "mem/sys.h"

/* --------------------------------------------------------------------------
 * Virtual memory
 * -------------------------------------------------------------------------- */
void* ray_vm_alloc(size_t size) {
    void* p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (p) ray_sys_track_add((int64_t)size);
    return p;
}

void ray_vm_free(void* ptr, size_t size) {
    if (!ptr) return;
    VirtualFree(ptr, 0, MEM_RELEASE);
    ray_sys_track_sub((int64_t)size);
}

void* ray_vm_reserve(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_READWRITE);
}

bool ray_vm_commit(void* ptr, size_t was, size_t n) {
    if (!VirtualAlloc(ptr, n, MEM_COMMIT, PAGE_READWRITE)) return false;
    ray_sys_track_add((int64_t)(n - was));
    return true;
}

void ray_vm_unreserve(void* ptr, size_t size, size_t committed) {
    (void)size;
    if (!ptr) return;
    VirtualFree(ptr, 0, MEM_RELEASE);
    ray_sys_track_sub((int64_t)committed);
}

/* No file identity here: the record index never takes the shortcut. */
void* ray_vm_map_file_id(const char* path, size_t* out_size, ray_file_id_t* id) {
    if (id) memset(id, 0, sizeof(*id));
    return ray_vm_map_file(path, out_size);
}

void* ray_vm_map_file(const char* path, size_t* out_size) {
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return NULL;

    LARGE_INTEGER file_size;
    if (!GetFileSizeEx(hFile, &file_size)) {
        CloseHandle(hFile);
        return NULL;
    }

    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_WRITECOPY, 0, 0, NULL);
    if (!hMap) {
        CloseHandle(hFile);
        return NULL;
    }

    void* p = MapViewOfFile(hMap, FILE_MAP_COPY, 0, 0, 0);

    /* We can close both handles; the mapping keeps the file open internally. */
    CloseHandle(hMap);
    CloseHandle(hFile);

    if (!p) return NULL;

    ray_sys_track_file_add((int64_t)file_size.QuadPart);
    if (out_size) *out_size = (size_t)file_size.QuadPart;
    return p;
}

void ray_vm_unmap_file(void* ptr, size_t size) {
    if (!ptr) return;
    /* munmap releases exactly [ptr, ptr+size) and is a no-op (EINVAL) for an
     * unaligned ptr — the heap relies on that when it frees a block living
     * inside a column's mapping (a passenger index).  UnmapViewOfFile instead
     * drops the WHOLE view containing ptr, which would pull the column out
     * from under its live references.  So only unmap at the view's own base;
     * an interior block goes away with the view.  The byte accounting still
     * follows the call, exactly as on POSIX. */
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) && mbi.AllocationBase == ptr)
        UnmapViewOfFile(ptr);
    ray_sys_track_file_sub((int64_t)size);
}

/* Read-only view of an open CRT descriptor (the CSV reader maps the file this
 * way, then closes the fd).  The view keeps the file alive on its own, so both
 * the mapping handle and the caller's fd may be closed afterwards. */
void* ray_vm_map_fd_ro(int fd, size_t size) {
    if (size == 0) return NULL;
    HANDLE hFile = (HANDLE)_get_osfhandle(fd);
    if (hFile == INVALID_HANDLE_VALUE) return NULL;
    HANDLE hMap = CreateFileMappingA(hFile, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hMap) return NULL;
    void* p = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, size);
    CloseHandle(hMap);
    if (!p) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

/* A zeroed, writable view backed by the paging file, released by
 * ray_vm_unmap_file (UnmapViewOfFile at the view's base): an in-memory
 * image that the code mapping files takes as one of its own.  Counted in
 * the file-mapping total.  NULL on failure. */
void* ray_vm_map_anon(size_t size) {
    if (size == 0) return NULL;
    HANDLE hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                     (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    if (!hMap) return NULL;
    void* p = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, size);
    CloseHandle(hMap);
    if (!p) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

void ray_vm_advise_seq(void* ptr, size_t size) {
    /* PrefetchVirtualMemory is Win8.1+. Best-effort; ignore failure. */
    WIN32_MEMORY_RANGE_ENTRY entry;
    entry.VirtualAddress = ptr;
    entry.NumberOfBytes  = size;
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &entry, 0);
}

size_t ray_vm_page_size(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize ? (size_t)si.dwPageSize : 4096;
}

void ray_vm_advise_willneed(void* ptr, size_t size) {
    if (!ptr || !size) return;
    atomic_fetch_add_explicit(&vm_willneed_bytes, size, memory_order_relaxed);
    WIN32_MEMORY_RANGE_ENTRY entry;
    entry.VirtualAddress = ptr;
    entry.NumberOfBytes  = size;
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &entry, 0);
}

void ray_file_advise_willneed(int fd, int64_t off, int64_t len) { (void)fd; (void)off; (void)len; }
void ray_vm_advise_program(void) {}

void ray_file_writeback_start(int fd, int64_t off, int64_t len) { (void)fd; (void)off; (void)len; }
int  ray_file_writebehind_begin(const char* path) { (void)path; return -1; }
void ray_file_writebehind_end(int fd) { (void)fd; }
int64_t ray_file_writeback_errors(void) { return 0; }
#ifdef DEBUG
void ray_file_writeback_test_hold(bool on) { (void)on; }
void ray_file_writeback_test_wait_held(void) {}
void ray_file_writeback_test_fail(bool on) { (void)on; }
#endif

void ray_sleep_ms(int ms) { Sleep((DWORD)ms); }

/* No cheap residency query here: report "not resident" so a read-ahead is
 * still requested (PrefetchVirtualMemory skips resident pages itself). */
bool ray_vm_resident(const void* ptr, size_t size) { (void)ptr; (void)size; return false; }
size_t ray_vm_resident_end(const void* ptr, size_t size) { (void)ptr; return size; }

void ray_vm_release(void* ptr, size_t size) {
    if (!ptr) return;
    /* DiscardVirtualMemory (Win8.1+) or fallback to decommit+recommit */
    DiscardVirtualMemory(ptr, size);
}

void ray_vm_release_block(void* blk, size_t bsize) {
    if (bsize > 4096) ray_vm_release((char*)blk + 4096, bsize - 4096);
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment) {
    /* VirtualFree(MEM_RELEASE) only accepts the exact base VirtualAlloc
     * returned, and a reservation cannot be trimmed.  So find an aligned
     * hole by reserving size+alignment, release it, and allocate exactly
     * `size` at the aligned address inside it.  Another thread may take the
     * hole in between; retry a few times.  The result is its own allocation
     * base, so ray_vm_free(ptr, size) releases it like any other block. */
    for (int attempt = 0; attempt < 16; attempt++) {
        void* probe = VirtualAlloc(NULL, size + alignment, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) return NULL;
        uintptr_t aligned = ((uintptr_t)probe + alignment - 1) & ~(alignment - 1);
        VirtualFree(probe, 0, MEM_RELEASE);
        void* p = VirtualAlloc((void*)aligned, size,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (p) {
            ray_sys_track_add((int64_t)size);
            return p;
        }
    }
    return NULL;
}

bool ray_vm_hugepage(void* ptr, size_t size) { (void)ptr; (void)size; return false; }
bool ray_vm_thp_enabled(void) { return false; }
bool ray_vm_lock(void* ptr, size_t size) { (void)ptr; (void)size; return false; }
void ray_vm_unlock(void* ptr, size_t size) { (void)ptr; (void)size; }
int ray_vm_release_locked(void* ptr, size_t size) { ray_vm_release(ptr, size); return 0; }
int ray_vm_release_block_locked(void* blk, size_t bsize) {
    ray_vm_release_block(blk, bsize);
    return 0;
}
int ray_vm_release_block_any(void* blk, size_t bsize) {
    ray_vm_release_block(blk, bsize);
    return 0;
}
bool ray_os_has_ipc_lock(void) { return false; }
int64_t ray_vm_locked_bytes(void) { return 0; }
void ray_os_raise_memlock(void) {}

/* --------------------------------------------------------------------------
 * Threading
 * -------------------------------------------------------------------------- */
typedef struct {
    ray_thread_fn fn;
    void*        arg;
} ray_thread_trampoline_t;

static DWORD WINAPI thread_trampoline(LPVOID raw) {
    ray_thread_trampoline_t ctx = *(ray_thread_trampoline_t*)raw;
    HeapFree(GetProcessHeap(), 0, raw);
    ctx.fn(ctx.arg);
    ray_heap_abandon();   /* as on POSIX: the thread's heap goes idle, not orphaned */
    return 0;
}

ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    ray_thread_trampoline_t* ctx = HeapAlloc(GetProcessHeap(), 0, sizeof(*ctx));
    if (!ctx) return RAY_ERR_OOM;
    ctx->fn  = fn;
    ctx->arg = arg;

    HANDLE h = CreateThread(NULL, 0, thread_trampoline, ctx, 0, NULL);
    if (!h) {
        HeapFree(GetProcessHeap(), 0, ctx);
        return RAY_ERR_OOM;
    }
    *t = (ray_thread_t)h;
    return RAY_OK;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    DWORD rc = WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
    return (rc == WAIT_OBJECT_0) ? RAY_OK : RAY_ERR_IO;
}

bool ray_thread_stack_bounds(uintptr_t* lo, uintptr_t* hi) {
    ULONG_PTR l = 0, h = 0;
    GetCurrentThreadStackLimits(&l, &h);
    if (!l || h <= l) return false;
    *lo = (uintptr_t)l;
    *hi = (uintptr_t)h;
    return true;
}

uint32_t ray_thread_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (uint32_t)si.dwNumberOfProcessors;
}
uint32_t ray_cpu_set_count(void) { return ray_thread_count(); }
void     ray_cpu_set_test_min_bytes(size_t n) { (void)n; }
void     ray_cpu_topology_test_root(const char* dir) { (void)dir; }
int      ray_thread_start_at(uint32_t k, uint32_t n) { (void)k; (void)n; return -1; }

/* Windows: no cheap topology read here — fall back to the logical count
 * (the SMT-aware default sizing is a POSIX-side optimization). */
uint32_t ray_physical_core_count(void) {
    return ray_thread_count();
}

int64_t ray_os_cgroup_mem_limit(void) { return 0; }
int64_t ray_os_cgroup_cpu_quota(void) { return 0; }
void    ray_os_cgroup_test_root(const char* dir) { (void)dir; }
bool    ray_os_cgroup_mem_dir(char* buf, size_t n) { if (n) buf[0] = 0; return false; }
bool    ray_os_cgroup_stat_flush(const char* cg) { (void)cg; return false; }

/* Sum of every level-3 cache instance reported by the processor topology
 * (each SYSTEM_LOGICAL_PROCESSOR_INFORMATION cache record is one instance).
 * 0 when the query fails. */
static uint64_t cache_llc_probe(void) {
    static uint64_t cached = UINT64_MAX;
    if (cached != UINT64_MAX) return cached;
    uint64_t bytes = 0;
    DWORD len = 0;
    GetLogicalProcessorInformation(NULL, &len);
    if (len > 0) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION* info = ray_sys_alloc(len);
        if (info) {
            if (GetLogicalProcessorInformation(info, &len)) {
                DWORD n = len / sizeof(*info);
                BYTE best_level = 0;
                for (DWORD i = 0; i < n; i++) {
                    if (info[i].Relationship != RelationCache) continue;
                    BYTE level = info[i].Cache.Level;
                    if (info[i].Cache.Type != CacheUnified && info[i].Cache.Type != CacheData) continue;
                    if (level > best_level) { best_level = level; bytes = 0; }
                    if (level == best_level) bytes += info[i].Cache.Size;
                }
            }
            ray_sys_free(info);
        }
    }
    cached = bytes;
    return bytes;
}

/* --------------------------------------------------------------------------
 * Semaphore
 * -------------------------------------------------------------------------- */
ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = CreateSemaphoreA(NULL, (LONG)initial_value, LONG_MAX, NULL);
    return (*s) ? RAY_OK : RAY_ERR_OOM;
}

void ray_sem_destroy(ray_sem_t* s) {
    if (*s) CloseHandle(*s);
    *s = NULL;
}

void ray_sem_wait(ray_sem_t* s) {
    WaitForSingleObject(*s, INFINITE);
}

void ray_sem_signal(ray_sem_t* s) {
    ReleaseSemaphore(*s, 1, NULL);
}

#endif /* RAY_OS_WINDOWS */

/* ==========================================================================
 * WASM (Emscripten)
 *
 * Single-threaded by construction.  VM allocs are plain malloc; mmap of
 * files goes through MEMFS via mmap()/munmap() (still works in emscripten
 * for files written into the in-memory FS).  Thread/semaphore ops are
 * stubs — pool.c will see thread_count() == 1 and skip worker creation.
 * ========================================================================== */
#if defined(RAY_OS_WASM)

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>        /* the failing call's errno, kept by ray_vm_map_file (#1886) */
#include <fcntl.h>
#include <unistd.h>
#include "mem/sys.h"

void* ray_vm_alloc(size_t size) {
    /* Emscripten provides MAP_ANONYMOUS; this is the cleanest way to get a
     * page-aligned region the heap can hand out.  Falls back to aligned
     * malloc if mmap is somehow refused (shouldn't happen on MEMFS). */
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        /* aligned_alloc requires size to be a multiple of alignment.
         * Round up to a 64KB WASM page. */
        size_t aligned = (size + 65535u) & ~(size_t)65535u;
        p = aligned_alloc(65536, aligned);
        /* zero-filled, as a fresh mapping is (ray_sys_alloc's contract) */
        if (p) memset(p, 0, aligned);
    }
    if (p) ray_sys_track_add((int64_t)size);
    return p;
}

void ray_vm_free(void* ptr, size_t size) {
    if (!ptr) return;
    if (munmap(ptr, size) != 0) ray_free_raw(ptr);
    ray_sys_track_sub((int64_t)size);
}

/* ray_vm_alloc counts the whole size, so committing adds nothing */
void* ray_vm_reserve(size_t size) { return ray_vm_alloc(size); }
bool  ray_vm_commit(void* ptr, size_t was, size_t n) { (void)ptr; (void)was; (void)n; return true; }
void  ray_vm_unreserve(void* ptr, size_t size, size_t committed) { (void)committed; ray_vm_free(ptr, size); }

/* No file identity here: the record index never takes the shortcut. */
void* ray_vm_map_file_id(const char* path, size_t* out_size, ray_file_id_t* id) {
    if (id) memset(id, 0, sizeof(*id));
    return ray_vm_map_file(path, out_size);
}

void* ray_vm_map_file(const char* path, size_t* out_size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;

    struct stat st;
    int st_rc = fstat(fd, &st);
    if (st_rc != 0 || st.st_size <= 0) {
        int e = st_rc != 0 ? errno : 0;
        close(fd);
        if (out_size) *out_size = 0;
        errno = e;   /* the failing call's, or 0 for an empty file (#1886) */
        return NULL;
    }

    size_t len = (size_t)st.st_size;
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    int map_errno = errno;
    close(fd);

    if (p == MAP_FAILED) { errno = map_errno; return NULL; }
    ray_sys_track_file_add((int64_t)len);
    if (out_size) *out_size = len;
    return p;
}

void ray_vm_unmap_file(void* ptr, size_t size) {
    if (!ptr) return;
    munmap(ptr, size);
    ray_sys_track_file_sub((int64_t)size);
}

void* ray_vm_map_fd_ro(int fd, size_t size) {
    if (size == 0) return NULL;
    void* p = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

/* A zeroed, writable private mapping with no file behind it, released by
 * ray_vm_unmap_file: an in-memory image that the code mapping files takes
 * as one of its own (a generated column).  Counted in the file-mapping
 * total, which ray_vm_unmap_file debits.  NULL on failure. */
void* ray_vm_map_anon(size_t size) {
    if (size == 0) return NULL;
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    ray_sys_track_file_add((int64_t)size);
    return p;
}

/* madvise hints are advisory and have no analog on WASM — no-ops. */
void ray_vm_advise_seq(void* ptr, size_t size)      { (void)ptr; (void)size; }
size_t ray_vm_page_size(void) {
    long ps = sysconf(_SC_PAGESIZE);
    return (ps > 0) ? (size_t)ps : 4096;
}
void ray_vm_advise_willneed(void* ptr, size_t size) {
    if (ptr && size) atomic_fetch_add_explicit(&vm_willneed_bytes, size, memory_order_relaxed);
}
void ray_file_advise_willneed(int fd, int64_t off, int64_t len) { (void)fd; (void)off; (void)len; }
void ray_vm_advise_program(void) {}
void ray_file_writeback_start(int fd, int64_t off, int64_t len) { (void)fd; (void)off; (void)len; }
int  ray_file_writebehind_begin(const char* path) { (void)path; return -1; }
void ray_file_writebehind_end(int fd) { (void)fd; }
int64_t ray_file_writeback_errors(void) { return 0; }
#ifdef DEBUG
void ray_file_writeback_test_hold(bool on) { (void)on; }
void ray_file_writeback_test_wait_held(void) {}
void ray_file_writeback_test_fail(bool on) { (void)on; }
#endif
void ray_sleep_ms(int ms)                          { (void)ms; }
bool ray_vm_resident(const void* ptr, size_t size)  { (void)ptr; (void)size; return true; }
size_t ray_vm_resident_end(const void* ptr, size_t size) { (void)ptr; return size; }
void ray_vm_release(void* ptr, size_t size)         { (void)ptr; (void)size; }

void ray_vm_release_block(void* blk, size_t bsize) {
    if (bsize > 4096) ray_vm_release((char*)blk + 4096, bsize - 4096);
}

void* ray_vm_alloc_aligned(size_t size, size_t alignment) {
    /* aligned_alloc requires size to be a multiple of alignment per C17. */
    size_t aligned_size = (size + alignment - 1) & ~(alignment - 1);
    void* p = aligned_alloc(alignment, aligned_size);
    /* Count the requested `size` to balance ray_vm_free(ptr, size). */
    if (p) ray_sys_track_add((int64_t)size);
    return p;
}

bool ray_vm_hugepage(void* ptr, size_t size) { (void)ptr; (void)size; return false; }
bool ray_vm_thp_enabled(void) { return false; }
bool ray_vm_lock(void* ptr, size_t size) { (void)ptr; (void)size; return false; }
void ray_vm_unlock(void* ptr, size_t size) { (void)ptr; (void)size; }
int ray_vm_release_locked(void* ptr, size_t size) { ray_vm_release(ptr, size); return 0; }
int ray_vm_release_block_locked(void* blk, size_t bsize) {
    ray_vm_release_block(blk, bsize);
    return 0;
}
int ray_vm_release_block_any(void* blk, size_t bsize) {
    ray_vm_release_block(blk, bsize);
    return 0;
}
bool ray_os_has_ipc_lock(void) { return false; }
int64_t ray_vm_locked_bytes(void) { return 0; }
void ray_os_raise_memlock(void) {}

/* Threading — return errors / 1.  pool.c with n_workers==0 (the result of
 * thread_count==1 ⇒ ncpu-1 == 0) never invokes thread_create. */
ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg) {
    (void)t; (void)fn; (void)arg;
    return RAY_ERR_NYI;
}

ray_err_t ray_thread_join(ray_thread_t t) {
    (void)t;
    return RAY_OK;
}

uint32_t ray_thread_count(void) { return 1; }
bool ray_thread_stack_bounds(uintptr_t* lo, uintptr_t* hi) { (void)lo; (void)hi; return false; }
uint32_t ray_cpu_set_count(void) { return ray_thread_count(); }
void     ray_cpu_set_test_min_bytes(size_t n) { (void)n; }
void     ray_cpu_topology_test_root(const char* dir) { (void)dir; }
int      ray_thread_start_at(uint32_t k, uint32_t n) { (void)k; (void)n; return -1; }
int64_t ray_os_cgroup_mem_limit(void) { return 0; }
int64_t ray_os_cgroup_cpu_quota(void) { return 0; }
void    ray_os_cgroup_test_root(const char* dir) { (void)dir; }
bool    ray_os_cgroup_mem_dir(char* buf, size_t n) { if (n) buf[0] = 0; return false; }
bool    ray_os_cgroup_stat_flush(const char* cg) { (void)cg; return false; }
static uint64_t cache_llc_probe(void) { return 0; }

/* Semaphore — counter-only.  Single-threaded so wait never blocks (the
 * counter must already be positive when wait fires). */
ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value) {
    *s = (int32_t)initial_value;
    return RAY_OK;
}

void ray_sem_destroy(ray_sem_t* s) { (void)s; }

void ray_sem_wait(ray_sem_t* s) {
    if (*s > 0) (*s)--;
}

void ray_sem_signal(ray_sem_t* s) { (*s)++; }

#endif /* RAY_OS_WASM */

#ifdef DEBUG
/* Test pin for the probed LLC size: routing that bounds replicated state by
 * the cache (group dense slabs) otherwise picks a different strategy on
 * every CI runner.  0 restores the platform probe. */
static uint64_t g_llc_for_test = 0;

void ray_cache_llc_set_for_test(uint64_t bytes) {
    g_llc_for_test = bytes;
}
#endif

uint64_t ray_cache_llc_bytes(void) {
#ifdef DEBUG
    if (g_llc_for_test) return g_llc_for_test;
#endif
    return cache_llc_probe();
}

/* ---- Free huge-page blocks (platform.h) ---------------------------------- */
size_t ray_vm_pmd_size(void) {
#if defined(RAY_OS_LINUX)
    static _Atomic(size_t) cached = 1;   /* 1: unread */
    size_t v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v == 1) {
        v = 0;
        size_t pg = vm_page_size();
        int fd = open("/sys/kernel/mm/transparent_hugepage/hpage_pmd_size", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[32];
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                unsigned long long b = strtoull(buf, NULL, 10);
                if (b > pg && (b & (b - 1)) == 0 && b <= ((unsigned long long)1 << 40)) v = (size_t)b;
            }
        } else {
#if defined(__x86_64__)
            if (pg == 4096) v = (size_t)2 << 20;
#endif
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v;
#else
    return 0;
#endif
}

#if defined(RAY_OS_LINUX)
#ifdef DEBUG
static _Atomic(const char*) vm_buddyinfo_test_path;
void ray_vm_test_buddyinfo_path_set(const char* path) {
    atomic_store_explicit(&vm_buddyinfo_test_path, path, memory_order_relaxed);
}
#endif

typedef struct {
    int64_t* bytes;
    int      ids[RAY_VM_MAX_NODES];
    int      max, nodes, pmd_order;
    size_t   page;
} vm_buddy_t;

/* One /proc/buddyinfo line, "Node 0, zone   Normal  87078  43481 ...": the
 * node, the zone's name, and the free block count of each order from 0.
 * The orders from the PMD order up add (count << order) pages to the
 * node's sum.  False for a line of another shape. */
static bool vm_buddy_line(vm_buddy_t* b, char* s) {
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return true;   /* a blank line */
    if (strncmp(s, "Node ", 5) != 0) return false;
    char* e;
    long id = strtol(s + 5, &e, 10);
    if (e == s + 5 || id < 0 || id > INT32_MAX || *e != ',') return false;
    s = e + 1;
    while (*s == ' ') s++;
    if (strncmp(s, "zone", 4) != 0 || (s[4] != ' ' && s[4] != '\t')) return false;
    s += 4;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return false;
    while (*s && *s != ' ' && *s != '\t') s++;   /* the zone's name */
    int slot = -1;
    for (int i = 0; i < b->nodes; i++)
        if (b->ids[i] == (int)id) { slot = i; break; }
    if (slot < 0) {
        if (b->nodes >= b->max) return false;
        slot = b->nodes++;
        b->ids[slot] = (int)id;
        b->bytes[slot] = 0;
    }
    int order = 0;
    for (;; order++) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        if (*s < '0' || *s > '9') return false;
        unsigned long long n = strtoull(s, &e, 10);
        s = e;
        if (order < b->pmd_order || n == 0) continue;
        if (order >= 40) return false;
        uint64_t block = (uint64_t)b->page << order;
        uint64_t have = (uint64_t)b->bytes[slot];
        uint64_t room = (uint64_t)INT64_MAX - have;
        b->bytes[slot] = n > room / block ? INT64_MAX : (int64_t)(have + n * block);
    }
    return order > 0;
}
#elif defined(DEBUG)
void ray_vm_test_buddyinfo_path_set(const char* path) { (void)path; }
#endif

int ray_vm_free_huge_bytes(int64_t* bytes, int max) {
#if defined(RAY_OS_LINUX)
    size_t pg = vm_page_size(), pmd = ray_vm_pmd_size();
    if (!bytes || max <= 0 || pmd <= pg) return 0;
    vm_buddy_t b = { .bytes = bytes, .max = max < RAY_VM_MAX_NODES ? max : RAY_VM_MAX_NODES,
                     .page = pg };
    while (((size_t)pg << b.pmd_order) < pmd) b.pmd_order++;
    const char* path = "/proc/buddyinfo";
#ifdef DEBUG
    const char* tp = atomic_load_explicit(&vm_buddyinfo_test_path, memory_order_relaxed);
    if (tp) path = tp;
#endif
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    /* Line by line through a stack buffer: a line holds a node, a zone and
     * a dozen or so counts, far below its size. */
    char buf[2048];
    size_t len = 0;
    bool ok = true, eof = false;
    while (ok) {
        char* nl = len ? memchr(buf, '\n', len) : NULL;
        if (!nl && !eof) {
            if (len >= sizeof(buf) - 1) { ok = false; break; }   /* a line past the buffer */
            ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { ok = false; break; }
            if (n == 0) eof = true;
            len += (size_t)n;
            continue;
        }
        if (!nl && len == 0) break;               /* the end */
        size_t take = nl ? (size_t)(nl - buf) : len;   /* the last line may lack its newline */
        buf[take] = '\0';
        ok = vm_buddy_line(&b, buf);
        size_t used = nl ? take + 1 : take;
        memmove(buf, buf + used, len - used);
        len -= used;
    }
    close(fd);
    return ok ? b.nodes : 0;
#else
    (void)bytes; (void)max;
    return 0;
#endif
}

/* ---- I/O counters for the traces ----------------------------------------- */
void ray_io_counters(bool thread, ray_io_counters_t* out) {
    *out = (ray_io_counters_t){0};
#if defined(RAY_OS_LINUX)
    struct rusage ru;
    if (getrusage(thread ? RUSAGE_THREAD : RUSAGE_SELF, &ru) == 0) out->majflt = ru.ru_majflt;
    FILE* f = fopen(thread ? "/proc/thread-self/io" : "/proc/self/io", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            long long v;
            if (sscanf(line, "read_bytes: %lld", &v) == 1) out->rd = v;
            else if (sscanf(line, "write_bytes: %lld", &v) == 1) out->wr = v;
            else if (sscanf(line, "cancelled_write_bytes: %lld", &v) == 1) out->cwr = v;
            else if (sscanf(line, "syscr: %lld", &v) == 1) out->syscr = v;
            else if (sscanf(line, "syscw: %lld", &v) == 1) out->syscw = v;
        }
        fclose(f);
    }
#else
    (void)thread;
#endif
}

/* ---- The stack floor for recursion guards (platform.h) ------------------- */
static RAY_TLS uintptr_t ray_stack_floor_tl;   /* 0: not read yet; 1: no bound */
static RAY_TLS uintptr_t ray_stack_end_tl;      /* the lowest address of the stack */
static RAY_TLS size_t ray_stack_room_tl;       /* half the stack less the reserve */
RAY_TLS bool ray_stack_ample_tl;
/* The reserve is a sixteenth of the stack, between 64 KB and 512 KB.  A
 * sanitizer build's frames reach 64 KB and more (the bytecode VM's, under
 * ASan at -O0), so there it is an eighth, between 256 KB and 1 MB: one
 * level of the deepest recursion must fit between two checks.  Never more
 * than half the stack. */
/* Out of line and cold: inlined into ray_stack_short, its locals brought a
 * frame and a stack-protector canary into every check.  The reserve is
 * sized on the stack left below this frame: glibc keeps a thread's static
 * TLS (about 87 KB here) at the top of the block it reports, and a thread
 * may keep large objects on its stack before the first check. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static uintptr_t ray_stack_floor_read(void) {
    uintptr_t lo, hi;
    if (!ray_thread_stack_bounds(&lo, &hi) || hi <= lo) return ray_stack_floor_tl = 1;
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    if (here > lo && here < hi) hi = here;
#endif
    uintptr_t size = hi - lo;
#if defined(RAY_STACK_SANITIZED)
    uintptr_t reserve = size / 8, rmin = (uintptr_t)256 << 10, rmax = (uintptr_t)1 << 20;
#else
    uintptr_t reserve = size / 16, rmin = (uintptr_t)64 << 10, rmax = (uintptr_t)512 << 10;
#endif
    if (reserve < rmin) reserve = rmin;
    if (reserve > rmax) reserve = rmax;
    if (reserve > size / 2) reserve = size / 2;
    ray_stack_room_tl = size / 2 - reserve;
    ray_stack_end_tl = lo;
    ray_stack_ample_tl = reserve >= (uintptr_t)384 << 10;
    return ray_stack_floor_tl = lo + reserve;
}

bool ray_stack_short(void) {
    uintptr_t floor = ray_stack_floor_tl;
    if (RAY_UNLIKELY(!floor)) floor = ray_stack_floor_read();
#if defined(__GNUC__) || defined(__clang__)
    /* This frame, just below the caller's: a local's address may lie on a
     * sanitizer's fake stack, which is not the thread's. */
    uintptr_t pos = (uintptr_t)__builtin_frame_address(0);
#else
    volatile char here = 0;
    uintptr_t pos = (uintptr_t)&here;
#endif
    return pos < floor;
}

static RAY_TLS size_t ray_stack_kept_tl;       /* added to the floor by ray_stack_keep */
bool ray_stack_keep(size_t bytes, size_t room, size_t* was) {
    uintptr_t floor = ray_stack_floor_tl;
    if (RAY_UNLIKELY(!floor)) floor = ray_stack_floor_read();
    *was = ray_stack_kept_tl;
    if (floor == 1) return true;
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t pos = (uintptr_t)__builtin_frame_address(0);
#else
    volatile char here = 0;
    uintptr_t pos = (uintptr_t)&here;
#endif
    size_t more = bytes > *was ? bytes - *was : 0;
    if (room > ray_stack_room_tl) room = ray_stack_room_tl;
    if (pos < floor || pos - floor < more + room) return false;
    ray_stack_kept_tl += more;
    ray_stack_floor_tl = floor + more;
    return true;
}
bool ray_stack_has(size_t bytes) {
    if (ray_stack_ample_tl) return true;
    if (RAY_UNLIKELY(!ray_stack_floor_tl)) ray_stack_floor_read();
    if (ray_stack_floor_tl == 1) return true;
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t pos = (uintptr_t)__builtin_frame_address(0);
#else
    volatile char here = 0;
    uintptr_t pos = (uintptr_t)&here;
#endif
    return pos > ray_stack_end_tl && pos - ray_stack_end_tl >= bytes;
}
size_t ray_stack_left(void) {
    uintptr_t floor = ray_stack_floor_tl;
    if (RAY_UNLIKELY(!floor)) floor = ray_stack_floor_read();
    if (floor == 1) return SIZE_MAX;
#if defined(__GNUC__) || defined(__clang__)
    uintptr_t pos = (uintptr_t)__builtin_frame_address(0);
#else
    volatile char here = 0;
    uintptr_t pos = (uintptr_t)&here;
#endif
    return pos > floor ? (size_t)(pos - floor) : 0;
}
void ray_stack_unkeep(size_t was) {
    if (RAY_LIKELY(ray_stack_kept_tl == was)) return;
    ray_stack_floor_tl -= ray_stack_kept_tl - was;
    ray_stack_kept_tl = was;
}

bool ray_env_flag(const char* name) {
    const char* v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

/* A secret's copy cleared before its memory is let go (#2589): a store the
 * compiler may not drop as dead, as it may a plain memset. */
#ifdef DEBUG
void (*ray_wipe_secret_test_hook)(const char* copy, const void* p, size_t n);
#endif
#if defined(RAY_OS_WINDOWS)
void ray_secure_zero(void* p, size_t n) {
    if (p && n) SecureZeroMemory(p, n);
}
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 25))
void ray_secure_zero(void* p, size_t n) {
    if (p && n) explicit_bzero(p, n);
}
#elif defined(RAY_OS_MACOS)
void ray_secure_zero(void* p, size_t n) {
    if (p && n) memset_s(p, n, 0, n);
}
#else
void ray_secure_zero(void* p, size_t n) {
    volatile unsigned char* b = (volatile unsigned char*)p;
    for (size_t i = 0; b && i < n; i++) b[i] = 0;
}
#endif
