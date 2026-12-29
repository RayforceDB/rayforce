/* Linux-only diagnostic for the probe-driven pf_walk dispatches in test_pool.c.
 * Only this executable wraps the fast library objects. */
#define _GNU_SOURCE
#include <rayforce.h>
#include "core/platform.h"
#include "core/pool.h"
#include "mem/heap.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { PAGE = 4096, ROWS = 1 << 20, TASKS = 8, PER = ROWS / TASKS, BLOCK = 8192,
       BYTES = ROWS * 8, CHUNK = 1 << 19, EVENTS = 64 };
static enum { NORMAL, EVICT, ERROR_PROBE, CACHED, DROP, DROP_ONE, OMIT_ONE, CACHE_ONE } mode;
static ray_pool_scan_t scan = { .esz = { 8, 8 }, .n = 2, .rows = ROWS };
static int fd[2];

typedef enum { PROBE, RANGE, ADVICE, DROPPED } kind_t;
static const char* const kinds[] = { "probe", "range", "advice", "dropped" };

typedef struct {
    kind_t kind;
    char column;
    size_t off, len, sample;
    int samples, rc, err;
    bool resident;
} event_t;

/* A task owns its log until dispatch returns. No printing or extra probes on
 * the workers. Keep the decisive (last) mincore result for each range. */
typedef struct {
    uint32_t worker;
    unsigned order, touched;
    bool overflow;
    int count;
    event_t events[EVENTS];
} task_t;
static task_t tasks[TASKS];
static _Thread_local unsigned order;
static _Thread_local task_t* current;
static _Thread_local event_t* probing;

static event_t* record(kind_t kind, const void* p, size_t len) {
    if (!current) return NULL;
    if (current->count == EVENTS) {
        current->overflow = true;
        return NULL;
    }
    event_t* e = &current->events[current->count++];
    e->kind = kind;
    e->column = '?';
    e->len = len;
    for (int c = 0; c < 2; c++) {
        size_t off = (uintptr_t)p - (uintptr_t)scan.base[c];
        if (off < BYTES && len <= BYTES - off) {
            e->column = 'A' + c;
            e->off = off;
        }
    }
    return e;
}

int __real_mincore(void*, size_t, unsigned char*);
bool __real_ray_vm_resident(const void*, size_t);
void __real_ray_vm_advise_willneed(void*, size_t);

int __wrap_mincore(void* p, size_t n, unsigned char* vec) {
    event_t* e = probing;
    if (!e) return __real_mincore(p, n, vec);
    if (mode == ERROR_PROBE && e->column == 'A' && e->len == 1) {
        errno = EAGAIN;
        e->rc = -1;
    } else {
        e->rc = __real_mincore(p, n, vec);
    }
    e->err = e->rc ? errno : 0;
    if (e->column != '?') e->sample = (uintptr_t)p - (uintptr_t)scan.base[e->column - 'A'];
    e->samples++;
    return e->rc;
}

bool __wrap_ray_vm_resident(const void* p, size_t n) {
    probing = record(n == 1 ? PROBE : RANGE, p, n);
    bool result = __real_ray_vm_resident(p, n);
    if (probing) probing->resident = result;
    probing = NULL;
    return result;
}

void __wrap_ray_vm_advise_willneed(void* p, size_t n) {
    bool first = scan.gate && current == &tasks[0] && p == scan.base[0] + BLOCK * 8;
    if (first && mode == OMIT_ONE) return;
    event_t* e = record(ADVICE, p, n);
    if (e && e->column == 'A' && (mode == DROP || (first && mode == DROP_ONE))) {
        e->kind = DROPPED;
        return;
    }
    __real_ray_vm_advise_willneed(p, n);
}

static void require(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "scan-trace setup failed at %s\n", what);
        exit(2);
    }
}

/* Separate unlinked files for each dispatch. MADV_RANDOM keeps a touch
 * from pulling in the next block. */
static void columns(void) {
    static const char block[BLOCK * 8];
    for (int c = 0; c < 2; c++) {
        char path[] = "scan-trace.XXXXXX";
        fd[c] = mkstemp(path);
        require(fd[c] >= 0 && !unlink(path), "mkstemp/unlink");
        for (int i = 0; i < BYTES; i += sizeof(block))
            require(write(fd[c], block, sizeof(block)) == sizeof(block), "write");
        require(!fdatasync(fd[c]) && !posix_fadvise(fd[c], 0, BYTES, POSIX_FADV_DONTNEED), "evict");
        void* p = mmap(NULL, BYTES, PROT_READ, MAP_PRIVATE, fd[c], 0);
        require(p != MAP_FAILED && !madvise(p, BYTES, MADV_RANDOM), "map");
        scan.base[c] = p;
    }
}

static void release_columns(void) {
    for (int c = 0; c < 2; c++) {
        munmap((void*)scan.base[c], BYTES);
        close(fd[c]);
    }
}

static void walk(void* both, uint32_t worker, int64_t start, int64_t end) {
    const volatile int64_t* a = (const volatile int64_t*)scan.base[0];
    const volatile int64_t* b = (const volatile int64_t*)scan.base[1];
    for (int64_t t = start; t < end; t++) {
        int64_t first = t * PER;
        if (!both) {
            current = &tasks[t];
            current->worker = worker;
            current->order = ++order;
        }
        ray_pool_scan_at(ROWS, first, first + PER);
        if (both) {
            /* Prime the old pool as pf_walk_both does. */
            (void)a[first + BLOCK / 2];
            (void)b[first + BLOCK / 2];
        } else {
            for (int i = 0; i < 16; i++) {
                (void)a[first + i * (PAGE / 8)];
                current->touched |= 1u << i;
            }
            if (mode == EVICT) {
                size_t off = (first + BLOCK / 2) * 8;
                require(!madvise((void*)(scan.base[0] + off), PAGE, MADV_DONTNEED) &&
                        !posix_fadvise(fd[0], off, PAGE, POSIX_FADV_DONTNEED), "midpoint eviction");
            }
        }
        for (int64_t r = first + BLOCK; r < first + PER; r += BLOCK)
            ray_pool_scan_at(ROWS, r, first + PER);
        current = NULL;
    }
}

static bool activates_a(const event_t* e) {
    return e->kind == PROBE && e->column == 'A' && !e->rc && e->resident;
}

/* Task numbers need not follow execution order. Once a worker finds A
 * resident it requests from the start of each later task without probing. */
static bool already_active(const task_t* task) {
    for (int t = 0; t < TASKS; t++) {
        const task_t* prev = &tasks[t];
        if (prev->worker != task->worker || prev->order >= task->order) continue;
        for (int i = 0; i < prev->count; i++)
            if (activates_a(&prev->events[i])) return true;
    }
    return false;
}

static bool report(const char* name, uint64_t bytes) {
    size_t forwarded = 0;
    int excluded = 0, missing = 0;
    bool complete = true;
    for (int t = 0; t < TASKS; t++) {
        task_t* task = &tasks[t];
        printf("%s task=%d worker=%u order=%u touched=%04x\n", name, t, task->worker, task->order, task->touched);
        if (task->touched != 0xffff || task->overflow) complete = false;
        /* Each task spans two chunks. Only its first is gated in. */
        size_t start = t * PER * 8;
        size_t end = start + (scan.gate ? CHUNK : PER * 8);
        size_t next = already_active(task) ? start : end;
        /* pool_scan_willneed advises immediately after a cold range check.
         * Match within this task, regardless of which worker claimed it. */
        const event_t* pending = NULL;
        for (int i = 0; i < task->count; i++) {
            event_t* e = &task->events[i];
            if (activates_a(e)) {
                if (next != end) complete = false;
                /* The probe is halfway through the preceding block. */
                next = e->off + BLOCK * 8 / 2;
                if (next < start || next >= end) complete = false;
            }
            if (e->kind == RANGE && e->column == 'A') {
                if (e->off != next || next >= end || e->len > end - next) complete = false;
                else next += e->len;
            }
            if (pending) {
                if (e->kind != ADVICE || e->column != pending->column ||
                    e->off != pending->off || e->len != pending->len) missing++;
            } else if (e->kind == ADVICE || e->kind == DROPPED) {
                complete = false;
            }
            pending = e->kind == RANGE && !e->resident ? e : NULL;
            printf("%s task=%d worker=%u %s %c off=%zu len=%zu", name, t, task->worker,
                   kinds[e->kind], e->column, e->off, e->len);
            if (e->column == '?') complete = false;
            if (e->kind == PROBE || e->kind == RANGE) {
                if (!e->samples) complete = false;
                printf(" samples=%d last_off=%zu rc=%d errno=%d %s\n", e->samples, e->sample, e->rc, e->err,
                       e->rc ? "error" : !e->resident ? "absent" : e->len == 1 ? "present" : "cached");
            } else {
                puts("");
                if (e->kind == ADVICE) forwarded += e->len;
                if (e->column != 'A' || (scan.gate &&
                    ((e->off / CHUNK) % 2 || e->len > CHUNK - e->off % CHUNK))) excluded++;
            }
        }
        if (next < end) {
            printf("%s task=%d worker=%u missing decision A off=%zu len=%zu\n",
                   name, t, task->worker, next, end - next);
            missing++;
        }
        if (pending) missing++;
    }
    size_t ceiling = scan.gate ? BYTES / 2 : BYTES;
    size_t floor = ceiling - TASKS * BLOCK * 8;
    bool valid = complete && forwarded == bytes && !excluded && bytes <= ceiling;
    bool pass = valid && bytes >= floor && !missing;
    printf("%s requested=%" PRIu64 " floor=%zu excluded=%d forwarded=%zu missing=%d %s\n",
           name, bytes, floor, excluded, forwarded, missing,
           pass ? "PASS" : valid && bytes < floor ? "SHORT" : "INVALID");
    return pass;
}

/* Replay a single worker that activated A but lost the entire first
 * decision. The remaining seven tasks exactly meet the gated floor. */
static bool lost_decision(void) {
    static const uint64_t gate = 0x5555;
    scan.gate = &gate;
    for (int t = 0; t < TASKS; t++) {
        task_t* task = &tasks[t];
        task->order = t + 1;
        task->touched = 0xffff;
        if (!t) {
            task->events[task->count++] = (event_t){
                .kind = PROBE, .column = 'A', .off = 32768, .len = 1,
                .sample = 32768, .samples = 1, .resident = true
            };
        } else {
            size_t off = t * PER * 8;
            task->events[task->count++] = (event_t){
                .kind = RANGE, .column = 'A', .off = off, .len = CHUNK, .sample = off, .samples = 1
            };
            task->events[task->count++] = (event_t){
                .kind = ADVICE, .column = 'A', .off = off, .len = CHUNK
            };
        }
    }
    return report("gated", (TASKS - 1) * CHUNK);
}

static bool dispatch(const char* name, bool gated) {
    uint64_t gate = 0x5555;
    scan.gate = gated ? &gate : NULL;
    scan.gate_log2 = 16;
    columns();
    memset(tasks, 0, sizeof(tasks));
    if (mode == CACHED || (gated && mode == CACHE_ONE)) {
        const volatile uint8_t* a = scan.base[0];
        int limit = mode == CACHE_ONE ? CHUNK : BYTES;
        for (int i = 0; i < limit; i += PAGE)
            if (!gated || (i / CHUNK) % 2 == 0) (void)a[i];
    }
    uint64_t before = ray_vm_willneed_bytes();
    ray_pool_dispatch_n(ray_pool_get(), walk, NULL, TASKS);
    bool ok = report(name, ray_vm_willneed_bytes() - before);
    release_columns();
    scan.gate = NULL;
    return ok;
}

static void init_pool(void) {
    /* One active worker requests seven full chunks after the first probe. */
    int workers = mode == DROP_ONE || mode == OMIT_ONE || mode == CACHE_ONE ? 1 : 4;
    require(ray_pool_init_total(workers) == RAY_OK && ray_pool_get()->scan_bytes, "pool or prefetch disabled");
}

static int finish(bool ok) {
    if (fflush(stdout) || ferror(stdout)) {
        fprintf(stderr, "scan-trace output failed\n");
        return 2;
    }
    return ok ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "lost-decision")) return finish(lost_decision());
    if (argc == 2 && !strcmp(argv[1], "evict")) mode = EVICT;
    else if (argc == 2 && !strcmp(argv[1], "error")) mode = ERROR_PROBE;
    else if (argc == 2 && !strcmp(argv[1], "cached")) mode = CACHED;
    else if (argc == 2 && !strcmp(argv[1], "drop")) mode = DROP;
    else if (argc == 2 && !strcmp(argv[1], "drop-one")) mode = DROP_ONE;
    else if (argc == 2 && !strcmp(argv[1], "omit-one")) mode = OMIT_ONE;
    else if (argc == 2 && !strcmp(argv[1], "cache-one")) mode = CACHE_ONE;
    else if (argc > 2 || (argc == 2 && strcmp(argv[1], "normal"))) {
        fprintf(stderr, "usage: scan-trace [normal|evict|error|cached|drop|drop-one|omit-one|cache-one|lost-decision]\n");
        return 2;
    }
    require(sysconf(_SC_PAGESIZE) == PAGE, "page size");
    const char* tmp = getenv("TMPDIR");
    require(!chdir(tmp && *tmp ? tmp : "/tmp"), "TMPDIR");
    printf("mode=%s\n", argc == 2 ? argv[1] : "normal");
    ray_heap_init();
    init_pool();
    ray_pool_scan_set(&scan);
    bool ok = dispatch("reported", false);
    ok &= dispatch("gated", true);
    ray_pool_destroy();

    init_pool();
    columns();
    ray_pool_dispatch_n(ray_pool_get(), walk, &scan, TASKS);
    ray_pool_destroy();
    release_columns();
    init_pool();
    ok &= dispatch("new-pool", false);
    ray_pool_scan_set(NULL);
    ray_pool_destroy();
    ray_heap_destroy();
    return finish(ok);
}
