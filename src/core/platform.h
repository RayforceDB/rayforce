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

#ifndef RAY_PLATFORM_H
#define RAY_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

/* --------------------------------------------------------------------------
 * OS detection
 * -------------------------------------------------------------------------- */
/* Detect WASM/Emscripten *before* Linux so we don't pull in Linux-only
 * headers (madvise, sem_*, pthread) that emscripten's sysroot stubs out.
 * platform.c provides a dedicated WASM arm with malloc/MEMFS shims. */
#if defined(__EMSCRIPTEN__)
  #define RAY_OS_WASM    1
#elif defined(__linux__)
  #define RAY_OS_LINUX   1
#elif defined(__APPLE__) && defined(__MACH__)
  #define RAY_OS_MACOS   1
#elif defined(_WIN32)
  #define RAY_OS_WINDOWS 1
#else
  #error "Unsupported platform"
#endif

/* --------------------------------------------------------------------------
 * Compiler hints
 * -------------------------------------------------------------------------- */
#if !defined(RAY_LIKELY)
#if defined(__GNUC__) || defined(__clang__)
  #define RAY_LIKELY(x)   __builtin_expect(!!(x), 1)
  #define RAY_UNLIKELY(x) __builtin_expect(!!(x), 0)
  #define RAY_ALIGN(n)    __attribute__((aligned(n)))
  #define RAY_INLINE      static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
  #define RAY_LIKELY(x)   (x)
  #define RAY_UNLIKELY(x) (x)
  #define RAY_ALIGN(n)    __declspec(align(n))
  #define RAY_INLINE      static __forceinline
#else
  #define RAY_LIKELY(x)   (x)
  #define RAY_UNLIKELY(x) (x)
  #define RAY_ALIGN(n)
  #define RAY_INLINE      static inline
#endif
#endif /* !RAY_LIKELY */

/* --------------------------------------------------------------------------
 * Thread-local storage
 * -------------------------------------------------------------------------- */
#if !defined(RAY_TLS)
#if defined(_MSC_VER)
  #define RAY_TLS __declspec(thread)
#else
  #define RAY_TLS _Thread_local
#endif
#endif /* !RAY_TLS */

/* --------------------------------------------------------------------------
 * Atomics
 * -------------------------------------------------------------------------- */
#if !defined(ray_atomic_inc)
#if defined(_MSC_VER)
  #include <intrin.h>
  /* MSVC Interlocked* return the NEW value; adjust to match fetch_add/
   * fetch_sub semantics (return OLD value).
   * _InterlockedIncrement returns new, subtract 1 to get pre-increment.
   * _InterlockedDecrement returns new, add 1 to get pre-decrement.
   * On ARM use _nf (no fence) / _rel variants for relaxed/release semantics. */
  #if defined(_M_ARM) || defined(_M_ARM64)
    #define ray_atomic_inc(p)   (_InterlockedIncrement_nf((volatile long*)(p)) - 1)
    #define ray_atomic_dec(p)   (_InterlockedDecrement_rel((volatile long*)(p)) + 1)
    #define ray_atomic_fence_acquire()  __dmb(_ARM_BARRIER_ISH)
  #else
    #define ray_atomic_inc(p)   (_InterlockedIncrement((volatile long*)(p)) - 1)
    #define ray_atomic_dec(p)   (_InterlockedDecrement((volatile long*)(p)) + 1)
    #define ray_atomic_fence_acquire()  _ReadWriteBarrier()
  #endif
  #define ray_atomic_load(p)  _InterlockedOr((volatile long*)(p), 0)
  #define ray_atomic_store(p, v) _InterlockedExchange((volatile long*)(p), (long)(v))
  #define ray_atomic_cas(p, expected, desired) \
      (_InterlockedCompareExchange((volatile long*)(p), (long)(desired), (long)(*(expected))) == (long)(*(expected)))
#else
  #include <stdatomic.h>
  #define ray_atomic_inc(p)   __atomic_fetch_add(p, 1, __ATOMIC_RELAXED)
  #define ray_atomic_dec(p)   __atomic_fetch_sub(p, 1, __ATOMIC_RELEASE)
  #define ray_atomic_load(p)  __atomic_load_n(p, __ATOMIC_ACQUIRE)
  #define ray_atomic_store(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)
  #define ray_atomic_cas(p, expected, desired) \
      __atomic_compare_exchange_n(p, expected, desired, 0, \
          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
  #define ray_atomic_fence_acquire()  __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif
#endif /* !ray_atomic_inc */

/* --------------------------------------------------------------------------
 * CPU spin-loop relax hint
 *
 * Emit inside busy-wait spin loops (spinlocks, pending-task waits) to cut
 * contention and power draw on SMT cores: `pause` on x86, `yield` on
 * aarch64, a no-op elsewhere.  Callers layer their own sched_yield()
 * escalation on top when a spin may run long.
 * -------------------------------------------------------------------------- */
#if defined(__x86_64__) || defined(__i386__)
  #define RAY_CPU_RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__)
  #define RAY_CPU_RELAX() __asm__ volatile("yield" ::: "memory")
#else
  #define RAY_CPU_RELAX() ((void)0)
#endif

/* --------------------------------------------------------------------------
 * Pull in the public header for ray_err_t, ray_t, etc.
 * -------------------------------------------------------------------------- */
#include <rayforce.h>

/* --------------------------------------------------------------------------
 * Thread types
 * -------------------------------------------------------------------------- */
#if defined(_WIN32)
  typedef void* ray_thread_t;
#else
  typedef unsigned long ray_thread_t;
#endif

typedef void (*ray_thread_fn)(void* arg);

/* --------------------------------------------------------------------------
 * Platform VM API
 * -------------------------------------------------------------------------- */
void* ray_vm_alloc(size_t size);
void  ray_vm_free(void* ptr, size_t size);
/* An array that grows in place: address space for `size` bytes, of which the
 * first `n` can be used once committed (again with a larger n to grow), zero
 * until written.  Only committed bytes count as memory.  Where address space
 * cannot be held apart from memory (WASM), reserving takes the memory. */
void* ray_vm_reserve(size_t size);
bool  ray_vm_commit(void* ptr, size_t was, size_t n);
void  ray_vm_unreserve(void* ptr, size_t size, size_t committed);
void* ray_vm_map_file(const char* path, size_t* out_size);
/* The identity of a mapped file, read from the descriptor the mapping was
 * made from (not the path, which may name another file by now): inode,
 * size, modification and status-change times in ns.  valid is false where
 * the platform gives none (Windows, WASM). */
typedef struct { bool valid; uint64_t ino, size; int64_t mtime_ns, ctime_ns; } ray_file_id_t;
void* ray_vm_map_file_id(const char* path, size_t* out_size, ray_file_id_t* id);
void* ray_vm_map_fd_ro(int fd, size_t size);
void  ray_vm_unmap_file(void* ptr, size_t size);
/* Zeroed writable memory released by ray_vm_unmap_file (a generated file image). */
void* ray_vm_map_anon(size_t size);
void  ray_vm_advise_seq(void* ptr, size_t size);
/* The host page size (sysconf / GetSystemInfo, read once; 4096 when the host
 * does not say): what a madvise start must be aligned to. */
size_t ray_vm_page_size(void);
/* Ask the kernel to start reading [ptr, ptr+size) of a file mapping now,
 * asynchronously, so a later access finds it resident.  Best effort. */
void  ray_vm_advise_willneed(void* ptr, size_t size);
/* Bytes asked for so far by ray_vm_advise_willneed, process-wide: the
 * pool's trace summary, and tests of readers that must ask before they
 * read a mapped column they sample. */
uint64_t ray_vm_willneed_bytes(void);
/* Ask the kernel to start reading bytes [off, off+len) of open file `fd`
 * into the page cache, without waiting, in steps it takes whole (one
 * request reads at most the device's read-ahead).  Not counted in
 * ray_vm_willneed_bytes.  Linux only; a no-op elsewhere.  Best effort. */
void ray_file_advise_willneed(int fd, int64_t off, int64_t len);
/* Ask the kernel to start reading the program's own file (its code and
 * constant data, as mapped at exec) into the page cache, without waiting:
 * read in one pass where startup and each query's first run would
 * otherwise fault the code in page by page.  Page cache only, no resident
 * memory of the process.  Once per process: later calls do nothing.
 * Linux; a no-op elsewhere, and for a program on squashfs (a snap), whose
 * read-ahead does not return before it has read. */
void ray_vm_advise_program(void);
/* Start writing back bytes [off, off+len) of open file `fd` without waiting
 * (Linux sync_file_range WRITE, issued by a background thread on a
 * descriptor of its own; a no-op elsewhere): a later fsync then finds them
 * on disk.  The descriptors the background thread holds, these and those
 * of ray_file_writebehind_begin, number at most RAY_FILE_WB_FDS; past that
 * the caller starts the writeback itself. */
#define RAY_FILE_WB_FDS 256
void  ray_file_writeback_start(int fd, int64_t off, int64_t len);
/* Write-behind of a file written once and not read again soon (Linux; a
 * no-op elsewhere): _begin opens `path` and starts writing all its pages
 * back, returning the descriptor (-1: none, also with RAY_FILE_WB_FDS
 * held); _end hands it over to have the writeback waited for, the pages
 * dropped from the page cache and the descriptor closed, so the cache
 * keeps what is read again instead.  Both
 * return at once: the background thread of ray_file_writeback_start does
 * the work, in order. */
int   ray_file_writebehind_begin(const char* path);
void  ray_file_writebehind_end(int fd);
/* Writeback requests failed so far, process-wide, once the background
 * thread has served every request (it waits for that, and the thread has
 * ended when it returns).  The waits of a write-behind's end take the
 * file's pending write error, so a later fsync of the file reports none:
 * a writer that handed files over checks this did not grow before it
 * trusts them.  ray_runtime_destroy calls it, so no thread is left behind
 * a runtime. */
int64_t ray_file_writeback_errors(void);

/* Whether the on/off switch `name` (RAY_CSV_TRACE, RAY_SYM_AUDIT, RAY_DFD,
 * RAYFORCE_NO_FSYNC, ...) is on: set to a value other than the empty string
 * and "0".  `NAME=` and `NAME=0` turn one off, for a process and the
 * processes it starts; there is no unsetenv in the language, and
 * (.os.setenv "NAME" "") or (.os.setenv "NAME" "0") is how a script turns
 * one off again.  Switches read as numbers (RAY_SYM_INDEX_MIN) parse their
 * value instead. */
bool ray_env_flag(const char* name);

/* Zero n bytes at p (NULL or 0 is a no-op) in a way the compiler keeps:
 * for a password's copies before they go out of scope or are freed. */
void ray_secure_zero(void* p, size_t n);
#ifdef DEBUG
/* Test hook (C tests only): told of each copy of a secret ray_wipe_secret
 * has just cleared, by the copy's name (#2589). */
extern void (*ray_wipe_secret_test_hook)(const char* copy, const void* p, size_t n);
#endif
/* ray_secure_zero on the copy of a secret named `copy`. */
static inline void ray_wipe_secret(const char* copy, void* p, size_t n) {
    ray_secure_zero(p, n);
#ifdef DEBUG
    if (ray_wipe_secret_test_hook) ray_wipe_secret_test_hook(copy, p, n);
#endif
}
#ifdef DEBUG
/* Test hooks (C tests only): with hold on, the background thread stops at
 * the next request it takes, before its writeback, until hold is turned
 * off; wait_held returns once it has stopped there.  With fail on, every
 * request counts as failed in ray_file_writeback_errors.  Disarmed by
 * ray_test_hooks_off. */
void ray_file_writeback_test_hold(bool on);
void ray_file_writeback_test_wait_held(void);
void ray_file_writeback_test_fail(bool on);
#endif
/* The I/O counters the converters' traces read: bytes read from and
 * written to storage, written bytes whose writeback was cancelled, read and
 * write calls, and major faults; of the process, or of the calling thread
 * (thread true).  Linux reads /proc/self/io (/proc/thread-self/io) and
 * getrusage; every field reads zero elsewhere, or where they cannot be read. */
typedef struct { int64_t rd, wr, cwr, syscr, syscw, majflt; } ray_io_counters_t;
void  ray_io_counters(bool thread, ray_io_counters_t* out);
void  ray_sleep_ms(int ms);
/* True when a sample of the pages of [ptr, ptr+size) is resident: a cheap
 * check (a handful of page probes) that a read-ahead would find nothing to
 * read.  Where residency cannot be queried it reports false. */
bool  ray_vm_resident(const void* ptr, size_t size);
/* How far into [ptr, ptr+size) pages are in RAM: to the end of the last
 * resident page (mincore), 0 if none; size where residency cannot be
 * queried. */
size_t ray_vm_resident_end(const void* ptr, size_t size);
void  ray_vm_release(void* ptr, size_t size);
/* Release the physical pages of a free block, but for its first page, which
 * holds the free-list links. */
void ray_vm_release_block(void* blk, size_t bsize);
void* ray_vm_alloc_aligned(size_t size, size_t alignment);
/* Hint the kernel to back [ptr, ptr+size) with huge pages.  Returns true
 * if the hint was issued (Linux THP); false where unsupported (macOS, WASM,
 * Windows). */
bool ray_vm_hugepage(void* ptr, size_t size);
/* Whether the kernel grants the huge pages ray_vm_hugepage advises: Linux
 * with transparent huge pages in "always" or "madvise" mode (read once) —
 * the PMD size's own mode (hugepages-<size>kB/enabled, Linux 6.8 and up)
 * where the kernel has one and it is not "inherit", else the global one.
 * False elsewhere. */
bool ray_vm_thp_enabled(void);
/* The size of a PMD-mapped transparent huge page: Linux's hpage_pmd_size
 * (2 MB on x86-64 with 4 KB pages, 512 MB on arm64 with 64 KB pages), read
 * once; 2 MB on x86-64 without that file.  0 where there is none. */
size_t ray_vm_pmd_size(void);
/* Free memory the kernel holds in blocks of a PMD huge page or larger, per
 * NUMA node: /proc/buddyinfo, the free blocks of order >= the PMD order
 * over each node's zones, in bytes, read anew on each call.  Fills
 * bytes[i] for the i-th node listed and returns the node count; 0 when it
 * cannot tell (no file, a line it cannot parse, more than `max` nodes,
 * no PMD size) and everywhere but Linux. */
#define RAY_VM_MAX_NODES 128
int ray_vm_free_huge_bytes(int64_t* bytes, int max);
#ifdef DEBUG
/* Read the free huge-page blocks from `path` instead of /proc/buddyinfo
 * (NULL: the real file).  For tests. */
void ray_vm_test_buddyinfo_path_set(const char* path);
#endif
/* Lock [ptr, ptr+size) of an anonymous mapping against swap-out, page by
 * page as each is faulted in (Linux: mlock2 MLOCK_ONFAULT); munmap unlocks
 * it.  False where it cannot be — RLIMIT_MEMLOCK, a kernel before 4.4, a
 * platform other than Linux — and nothing is locked then (errno says why). */
bool    ray_vm_lock(void* ptr, size_t size);
/* Unlock a range ray_vm_lock locked; its pages stay. */
void    ray_vm_unlock(void* ptr, size_t size);
/* ray_vm_release / ray_vm_release_block for a locked range, which
 * MADV_DONTNEED refuses: MADV_DONTNEED_LOCKED (Linux 5.18), else unlock,
 * release and lock again.  0: released, still locked; 1: released, left
 * unlocked (the lock again failed); -1: nothing released. */
int     ray_vm_release_locked(void* ptr, size_t size);
int     ray_vm_release_block_locked(void* blk, size_t bsize);
/* For a block whose lock is not known: MADV_DONTNEED, and where that is
 * refused for a lock, as ray_vm_release_block_locked.  Same returns. */
int     ray_vm_release_block_any(void* blk, size_t bsize);
/* Whether this process holds CAP_IPC_LOCK, past RLIMIT_MEMLOCK (Linux). */
bool    ray_os_has_ipc_lock(void);
/* Bytes of this process's locked mappings (VmLck); 0 where unknown. */
int64_t ray_vm_locked_bytes(void);
/* Raise RLIMIT_MEMLOCK's soft limit to its hard limit (Linux; a no-op
 * elsewhere, and where it already is). */
void    ray_os_raise_memlock(void);

/* --------------------------------------------------------------------------
 * Threading API
 * -------------------------------------------------------------------------- */
ray_err_t ray_thread_create(ray_thread_t* t, ray_thread_fn fn, void* arg);
ray_err_t ray_thread_join(ray_thread_t t);
uint32_t ray_thread_count(void);
/* The calling thread's stack as [*lo, *hi) (the stack grows down from hi).
 * False when the platform does not say; the caller then has no bound. */
bool     ray_thread_stack_bounds(uintptr_t* lo, uintptr_t* hi);

/* Recursion that the input's depth drives (the evaluator, the compiler,
 * the parser, a compiled body re-entered from a builtin, the readers)
 * checks ray_stack_short() at each level, or every few levels where a
 * level is cheap, and fails cleanly once it is true:
 * the thread's stack is then down to its reserve, the room left for the
 * calls below one level and for the error path.  What a level costs is
 * the build's choice (an unoptimized sanitizer build's frames are ten to
 * a hundred times an optimized one's), and a thread may run on a stack
 * far smaller than the main thread's, so a level count alone holds on
 * none of them.  The bound is read once per thread; where the platform
 * does not give it, nothing is ever short.  It is out of line, so a caller
 * that checks every few levels pays nothing for the thread-local read on
 * the levels between. */
bool ray_stack_short(void);

/* Keeps `bytes` more than the reserve free until ray_stack_unkeep: for a
 * walk of known depth that makes no check of its own and may start at any
 * point in between.  *was is for ray_stack_unkeep; keeping less than is
 * kept already changes nothing.  False, with nothing changed, when that and
 * `room` more are not free here; of a small stack no more than half is
 * asked for `room` and the reserve. */
bool ray_stack_keep(size_t bytes, size_t room, size_t* was);
void ray_stack_unkeep(size_t was);
/* Are `bytes` left to the end of the stack, the reserve included?  For a
 * function whose own tables are on the stack. */
bool ray_stack_has(size_t bytes);
/* The bytes left above the reserve (and what ray_stack_keep keeps) here:
 * what a recursion checking ray_stack_short may still take.  0 when the
 * stack is short already, SIZE_MAX when the platform gives no bound. */
size_t ray_stack_left(void);
/* Is the reserve itself 384 KB or more, as on an 8 MB stack?  It then holds
 * what the engine's functions and the bounded walks take. */
extern RAY_TLS bool ray_stack_ample_tl;        /* false until the floor is read */
static inline bool ray_stack_ample(void) { return ray_stack_ample_tl; }
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
  #define RAY_STACK_SANITIZED 1
#elif defined(__has_feature)
  #if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    #define RAY_STACK_SANITIZED 1
  #endif
#endif

/* The CPUs this process may run on: the affinity mask on Linux (taskset, a
 * cpuset or docker --cpuset-cpus narrow it), ray_thread_count elsewhere. */
uint32_t ray_cpu_set_count(void);
/* Moves the calling thread to a CPU of its affinity mask chosen by k of n
 * threads, then gives the whole mask back: the thread starts there and the
 * scheduler keeps it unless it has a reason to move it.  The mask's CPUs
 * are taken one per core first (cores in order, then the other SMT
 * siblings); with at most one thread a core the position is k*cores/n (mod
 * cores), else k (mod the CPUs).  The CPU it moved to, or -1 when it did
 * nothing (n == 0, a mask of one CPU, a mask it cannot read or set;
 * elsewhere than Linux always). */
int      ray_thread_start_at(uint32_t k, uint32_t n);
/* Test hook: a root the CPU topology (sysfs .../cpu<N>/topology) is read
 * under, read again from the next placement on; NULL: the real one. */
void     ray_cpu_topology_test_root(const char* dir);
/* Test hook: a mask buffer below n bytes fails as on a kernel with a wider
 * mask (EINVAL), so the retry with a larger buffer is exercised; 0 = none. */
void     ray_cpu_set_test_min_bytes(size_t n);
/* Physical cores (SMT siblings collapsed); falls back to the logical
 * count when topology is unavailable. */
uint32_t ray_physical_core_count(void);
/* Total last-level cache capacity summed over every LLC instance (bytes);
 * 0 when the platform cannot report it.  Bounds replicated per-task state
 * whose random-access working set must stay cache-resident to scale. */
uint64_t ray_cache_llc_bytes(void);
/* Memory limit imposed on this process by its container / cgroup (bytes):
 * the smallest cgroup v2 memory.max or v1 memory.limit_in_bytes found on
 * the process's cgroup and its ancestors.  0 when none is set, or on
 * platforms without cgroups. */
int64_t ray_os_cgroup_mem_limit(void);
/* CPU quota of this process's cgroup (docker --cpus, systemd CPUQuota=), in
 * millicpus: the smallest v2 cpu.max or v1 cfs quota over its period on the
 * cgroup and its ancestors.  0 when none is set, or without cgroups. */
int64_t ray_os_cgroup_cpu_quota(void);
/* Test hook: read /proc/self/{cgroup,mountinfo} and the cgroup files of the
 * quota from under `dir` (NULL: the real ones). */
void    ray_os_cgroup_test_root(const char* dir);
/* The directory of the cgroup that sets that limit, into buf[n]; false when
 * no limit is set, or on platforms without cgroups. */
bool    ray_os_cgroup_mem_dir(char* buf, size_t n);
/* Read the memory.stat of cgroup `cg` (a directory from
 * ray_os_cgroup_mem_dir), for what reading does: the kernel updates a
 * cgroup's statistics lazily and flushes them when the file is read.  With
 * open/read, no stdio.  false when there is no such file (and on platforms
 * without cgroups). */
bool    ray_os_cgroup_stat_flush(const char* cg);
#ifdef DEBUG
/* Pin ray_cache_llc_bytes to `bytes` (0 = probe again). */
void ray_cache_llc_set_for_test(uint64_t bytes);
#endif

void ray_parallel_begin(void);
void ray_parallel_end(void);
extern _Atomic(uint32_t) ray_parallel_flag;

/* --------------------------------------------------------------------------
 * Semaphore (platform-specific, not in the public header)
 * -------------------------------------------------------------------------- */
#if defined(RAY_OS_WINDOWS)
  typedef void* ray_sem_t;  /* HANDLE */
#elif defined(RAY_OS_MACOS)
  #include <dispatch/dispatch.h>
  typedef dispatch_semaphore_t ray_sem_t;
#elif defined(RAY_OS_WASM)
  /* WASM is single-threaded by construction; semaphores are no-op stubs. */
  typedef int32_t ray_sem_t;
#else
  #include <semaphore.h>
  typedef sem_t ray_sem_t;
#endif

ray_err_t ray_sem_init(ray_sem_t* s, uint32_t initial_value);
void     ray_sem_destroy(ray_sem_t* s);
void     ray_sem_wait(ray_sem_t* s);
void     ray_sem_signal(ray_sem_t* s);

/* A 32-bit word threads sleep on (Linux futex, process-private):
 * ray_word_wait sleeps while *w == v and returns on a wake, on a signal, or
 * at once when *w != v already; ray_word_wake wakes up to n sleepers of w
 * in one call.  Elsewhere RAY_HAVE_WORD_WAIT is 0 and callers keep a
 * semaphore. */
#if defined(RAY_OS_LINUX)
  #define RAY_HAVE_WORD_WAIT 1
void     ray_word_wait(_Atomic(uint32_t)* w, uint32_t v);
void     ray_word_wake(_Atomic(uint32_t)* w, uint32_t n);
#else
  #define RAY_HAVE_WORD_WAIT 0
#endif

#endif /* RAY_PLATFORM_H */
