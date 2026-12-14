/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#ifndef RAY_OS_WINDOWS
#  define _GNU_SOURCE   /* fileno(), gmtime_r() */
#endif

#include "core/termesc.h"   /* paths and codes printed escaped (#1935) */
#include "journal.h"
#include "fileio.h"
#include "serde.h"
#include "core/ipc.h"
#include "core/timer.h"
#include "lang/eval.h"
#include "lang/env.h"
#include "mem/sys.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef RAY_OS_WINDOWS
#  include <unistd.h>
#  include <sys/stat.h>
#  include <fcntl.h>
#endif

#define RAY_JOURNAL_PATH_MAX 1024

/* Module-private state.  Single-threaded by construction (the IPC
 * dispatch loop is single-threaded for eval_payload, and replay runs
 * from main before any worker thread spins up). */
static struct {
    ray_journal_mode_t mode;
    FILE*              fp;
    char               base[RAY_JOURNAL_PATH_MAX];
    char               log_path[RAY_JOURNAL_PATH_MAX];
    bool               in_replay;
    int64_t            log_gen;    /* live log's generation id, 0 = legacy/unknown */
    ray_fd_t           lock_fd;    /* <base>.lk, held while the journal is open */
    char               lock_path[RAY_JOURNAL_PATH_MAX];   /* the held <base>.lk */
    /* Identity of the last journal whose open SUCCEEDED (for
     * ray_journal_info).  log_path/mode above are assigned before the open
     * is attempted, so they can describe a failed attempt; these are only
     * written once the log is open with its preamble, and cleared by purge. */
    bool               opened_ok;
    ray_journal_mode_t ok_mode;
    char               ok_path[RAY_JOURNAL_PATH_MAX];
} g_journal = {
    .mode      = RAY_JOURNAL_OFF,
    .fp        = NULL,
    .base      = {0},
    .log_path  = {0},
    .in_replay = false,
    .log_gen   = 0,
    .lock_fd   = RAY_FD_INVALID,
    .opened_ok = false,
    .ok_mode   = RAY_JOURNAL_OFF,
    .ok_path   = {0},
};

/* One writer per journal base.  The journal is single-writer (an entry is
 * two writes, a roll renames the live log, a snapshot writes a fixed temp
 * name), so this process holds an exclusive lock on <base>.lk while it has
 * the journal open, and a second opener fails instead of interleaving.
 * .log.purge removes the lock file while holding it; a lock taken on a file
 * that was removed meanwhile is dropped and taken again on the new one, so
 * two openers can never hold locks on different files.  A lock still held
 * for another base (a roll that failed to reopen its log) is dropped first.
 * *missing, when given, tells that the lock file could not be created
 * because its directory is gone. */
static void journal_unlock(void);
static ray_err_t journal_lock(const char* base, bool* missing) {
    if (missing) *missing = false;
    char path[RAY_JOURNAL_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s.lk", base);
    if (n <= 0 || (size_t)n >= sizeof(path)) return RAY_ERR_DOMAIN;
    if (g_journal.lock_fd != RAY_FD_INVALID) {
        if (strcmp(g_journal.lock_path, path) == 0) return RAY_OK;
        journal_unlock();
    }
    int open_err = 0;
    for (int attempt = 0; attempt < 8; attempt++) {
        /* Open for writing: flock emulated over byte-range locks (NFS, SMB)
         * takes an exclusive lock only on a writable fd.  A lock file that
         * is not ours to write (another user's) is still locked through a
         * read-only fd, so it serialises with that user's process. */
        ray_fd_t fd = ray_file_open(path, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
        if (fd == RAY_FD_INVALID) {
            int e = errno;
            if (e == EACCES || e == EROFS) {
                fd = ray_file_open(path, RAY_OPEN_READ);
                /* Removed between the two opens: try again. */
                if (fd == RAY_FD_INVALID && errno == ENOENT) { open_err = e; continue; }
            }
            if (fd == RAY_FD_INVALID) {
                /* Only a missing directory means nobody can hold it. */
                if (missing) *missing = e == ENOENT;
                ray_esc_fprintf(stderr, "log: ERROR  cannot open %s: %s\n", path, strerror(e));
                return RAY_ERR_IO;
            }
        }
#ifndef RAY_OS_WINDOWS
        /* A program started with .sys.exec must not keep the lock alive
         * after this process exits. */
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
        if (ray_file_trylock_ex(fd) != RAY_OK) {
#ifdef RAY_OS_WINDOWS
            bool held = true;
#else
            int e = errno;
            bool held = e == EWOULDBLOCK || e == EAGAIN;
#endif
            ray_file_close(fd);
            if (held)
                ray_esc_fprintf(stderr, "log: ERROR  journal %s is open in another process\n", base);
#ifndef RAY_OS_WINDOWS
            else
                ray_esc_fprintf(stderr, "log: ERROR  cannot lock %s: %s\n", path, strerror(e));
#endif
            return RAY_ERR_IO;
        }
#ifndef RAY_OS_WINDOWS
        struct stat held, named;
        if (fstat(fd, &held) != 0 || stat(path, &named) != 0 ||
            held.st_ino != named.st_ino || held.st_dev != named.st_dev) {
            ray_file_close(fd);                  /* purged under us: retry */
            continue;
        }
#endif
        g_journal.lock_fd = fd;
        memcpy(g_journal.lock_path, path, (size_t)n + 1);
        return RAY_OK;
    }
    if (open_err)
        ray_esc_fprintf(stderr, "log: ERROR  cannot open %s: %s\n", path, strerror(open_err));
    return RAY_ERR_IO;
}

static void journal_unlock(void) {
    if (g_journal.lock_fd == RAY_FD_INVALID) return;
    (void)ray_file_unlock(g_journal.lock_fd);
    ray_file_close(g_journal.lock_fd);
    g_journal.lock_fd = RAY_FD_INVALID;
}

/* ── helpers ──────────────────────────────────────────────────────── */

static bool path_join_ext(char* dst, size_t dstsz, const char* base, const char* ext) {
    int n = snprintf(dst, dstsz, "%s%s", base, ext);
    return n > 0 && (size_t)n < dstsz;
}

static bool file_exists(const char* path) {
#ifdef RAY_OS_WINDOWS
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

/* ── log generation preamble (#420) ──────────────────────────────────
 *
 * Snapshot-then-roll is two renames that are individually but not
 * jointly atomic.  A crash between them leaves a fresh <base>.qdb next
 * to the OLD <base>.log whose entries are already baked into that
 * snapshot; replaying it applies every entry twice (entries are
 * arbitrary expressions — not idempotent).  The same happens without a
 * crash when the roll's rename fails and the old log is reopened for
 * append.
 *
 * The fix is identity, not ordering: a fresh log starts with a 16-byte
 * preamble carrying a generation id, and the snapshot records inside
 * the .qdb which (generation, byte length) it covers.  Recovery then
 * replays the live log only PAST the covered offset when the ids
 * match — a crash in the window replays nothing; the roll-failure
 * append path replays exactly the post-snapshot tail.  A log without
 * the preamble (pre-#420) keeps today's full-replay behavior.
 *
 * The preamble cannot be confused with a frame: entries start with
 * RAY_SERDE_PREFIX, not this magic. */

#define RAY_JLOG_MAGIC     "RAYJLG1"        /* 7 chars + NUL = 8 bytes */
#define RAY_JLOG_PREAMBLE  16

/* The sym key the snapshot dict reserves for the coverage marker; the
 * recovery bind loop skips it.  Value: I64 vec [generation, bytes]. */
#define RAY_JLOG_COVER_KEY ".journal.covered"

/* Probe a log file's preamble.  Returns the byte offset where frames
 * start (0 for a legacy headerless log) and sets *out_gen (0 legacy). */
static int64_t jlog_probe(const char* path, int64_t* out_gen) {
    if (out_gen) *out_gen = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t pre[RAY_JLOG_PREAMBLE];
    size_t r = fread(pre, 1, sizeof(pre), f);
    fclose(f);
    if (r != sizeof(pre) || memcmp(pre, RAY_JLOG_MAGIC, 8) != 0) return 0;
    int64_t gen;
    memcpy(&gen, pre + 8, sizeof(gen));
    if (out_gen) *out_gen = gen;
    return RAY_JLOG_PREAMBLE;
}

/* The generation of an open log, 0 when it has no preamble; the position
 * is left where it was.  False on a read or seek failure. */
static bool jlog_gen_of(FILE* f, int64_t* out_gen) {
    *out_gen = 0;
    long pos = ftell(f);
    if (pos < 0 || fseek(f, 0, SEEK_SET) != 0) return false;
    uint8_t pre[RAY_JLOG_PREAMBLE];
    size_t r = fread(pre, 1, sizeof(pre), f);
    bool failed = ferror(f) != 0;
    clearerr(f);
    if (fseek(f, pos, SEEK_SET) != 0 || failed) return false;
    if (r == sizeof(pre) && memcmp(pre, RAY_JLOG_MAGIC, 8) == 0)
        memcpy(out_gen, pre + 8, sizeof(*out_gen));
    return true;
}

/* Generation ids need only be distinct across the rolls of one journal;
 * wall-clock ms with a low sequence salt is ample. */
static int64_t jlog_fresh_gen(void) {
    static int64_t seq = 0;
    return (ray_time_now_ms() << 12) | (++seq & 0xFFF);
}

/* Read fixed-size buffer in a loop — fread can short-read on signals.
 * Returns SIZE_MAX on a real I/O error (vs. clean EOF) so the caller
 * can distinguish "log ended cleanly" from "torn read mid-frame".  The
 * difference matters: clean EOF after N entries means N replayed; an
 * error mid-frame must abort with RAY_JREPLAY_IO so we don't open the
 * log for append on top of a partially-replayed state. */
static size_t read_full(FILE* f, void* buf, size_t want) {
    uint8_t* p = (uint8_t*)buf;
    size_t   got = 0;
    while (got < want) {
        size_t n = fread(p + got, 1, want - got, f);
        if (n == 0) {
            if (ferror(f)) return SIZE_MAX;
            break;
        }
        got += n;
    }
    return got;
}

/* Decompress an IPC payload in place if the COMPRESSED flag is set;
 * otherwise no-op.  Returns owned buffer + length on success (caller
 * frees with ray_sys_free), NULL on failure.  When no decompression
 * is needed, *out_owned is set to false and *out_buf aliases payload. */
static bool decompress_if_needed(const ray_ipc_header_t* hdr,
                                 const uint8_t* payload, int64_t payload_len,
                                 uint8_t** out_buf, int64_t* out_len,
                                 bool* out_owned)
{
    if (!(hdr->flags & RAY_IPC_FLAG_COMPRESSED)) {
        *out_buf   = (uint8_t*)payload;
        *out_len   = payload_len;
        *out_owned = false;
        return true;
    }
    if (payload_len < 4) return false;
    uint32_t uncomp_size;
    memcpy(&uncomp_size, payload, 4);
    if (uncomp_size == 0 || uncomp_size > 256u * 1024u * 1024u) return false;

    uint8_t* tmp = (uint8_t*)ray_sys_alloc(uncomp_size);
    if (!tmp) return false;
    size_t dlen = ray_ipc_decompress(payload + 4, (size_t)payload_len - 4,
                                     tmp, uncomp_size);
    if (dlen != uncomp_size) { ray_sys_free(tmp); return false; }
    *out_buf   = tmp;
    *out_len   = (int64_t)uncomp_size;
    *out_owned = true;
    return true;
}

/* Evaluate a deserialized message exactly as eval_payload would: string
 * payloads run through ray_eval_str, everything else through ray_eval. */
/* The notes of a log (RAY_IPC_MSG_JNOTE): after a restricted request
 * whose trusted calls ran lifted, the server writes an I64 vector of the
 * log generation and offset of that request's frame, then the identities
 * of those calls.  A note names its request, so frames logged between the
 * two (requests a peer pushed back while a trusted body waited on it) do
 * not come between them.  Collected in one pass before replay. */
typedef struct { int64_t off; ray_t* note; } lift_note_t;
typedef struct { lift_note_t* v; int64_t n, cap; } lift_notes_t;

static void lift_notes_free(lift_notes_t* ns) {
    for (int64_t i = 0; i < ns->n; i++) ray_release(ns->v[i].note);
    if (ns->v) ray_sys_free(ns->v);
    *ns = (lift_notes_t){0};
}

static int lift_note_cmp(const void* a, const void* b) {
    int64_t x = ((const lift_note_t*)a)->off, y = ((const lift_note_t*)b)->off;
    return x < y ? -1 : x > y;
}

/* Reads from the current position to the end, or to the first frame that
 * does not parse, which the replay loop reports; leaves the position where
 * it was.  False when memory ran out. */
static bool lift_notes_collect(FILE* f, int64_t gen, lift_notes_t* ns) {
    *ns = (lift_notes_t){0};
    long start = ftell(f);
    if (start < 0) return true;
    bool ok = true;
    for (;;) {
        ray_ipc_header_t h;
        if (read_full(f, &h, sizeof(h)) != sizeof(h)) break;
        if (h.prefix != RAY_SERDE_PREFIX || !ray_serde_wire_version_supported(h.version) ||
            h.endian != RAY_SERDE_ENDIAN || h.size <= 0 || h.size > 256LL*1024*1024) break;
        if (h.msgtype != RAY_IPC_MSG_JNOTE || (h.flags & RAY_IPC_FLAG_COMPRESSED)) {
            if (fseek(f, (long)h.size, SEEK_CUR) != 0) break;
            continue;
        }
        uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)h.size);
        if (!buf) { ok = false; break; }
        if (read_full(f, buf, (size_t)h.size) != (size_t)h.size) { ray_sys_free(buf); break; }
        int64_t len = h.size;
        ray_t* v = ray_de_raw_version(buf, &len, h.version);
        ray_sys_free(buf);
        if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); continue; }
        const int64_t* d = (const int64_t*)ray_data(v);
        if (v->type != RAY_I64 || v->len < 2 || d[0] != gen) { ray_release(v); continue; }
        if (ns->n == ns->cap) {
            int64_t cap = ns->cap ? ns->cap * 2 : 16;
            lift_note_t* nv = (lift_note_t*)ray_sys_alloc((size_t)cap * sizeof(lift_note_t));
            if (!nv) { ray_release(v); ok = false; break; }
            if (ns->n) memcpy(nv, ns->v, (size_t)ns->n * sizeof(lift_note_t));
            if (ns->v) ray_sys_free(ns->v);
            ns->v = nv;
            ns->cap = cap;
        }
        ns->v[ns->n++] = (lift_note_t){ d[1], v };
    }
    if (fseek(f, start, SEEK_SET) != 0) ok = false;
    if (!ok) lift_notes_free(ns);
    /* By offset, for the lookup: a nested request's note precedes its
     * outer request's, so the log does not hold them in that order. */
    else if (ns->n > 1) qsort(ns->v, (size_t)ns->n, sizeof(lift_note_t), lift_note_cmp);
    return ok;
}

/* The note of the request whose frame starts at `off` (borrowed), or NULL. */
static ray_t* lift_notes_find(const lift_notes_t* ns, int64_t off) {
    int64_t lo = 0, hi = ns->n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (ns->v[mid].off < off) lo = mid + 1; else hi = mid;
    }
    return lo < ns->n && ns->v[lo].off == off ? ns->v[lo].note : NULL;
}

static ray_t* eval_one(ray_t* msg) {
    if (!msg || RAY_IS_ERR(msg)) return msg;
    if (msg->type == -RAY_STR) {
        const char* s = ray_str_ptr(msg);
        size_t      n = ray_str_len(msg);
        if (!s || n == 0) return RAY_NULL_OBJ;
        char* tmp = (char*)ray_sys_alloc(n + 1);
        if (!tmp) return ray_error("oom", NULL);
        memcpy(tmp, s, n);
        tmp[n] = '\0';
        ray_t* r = ray_eval_str(tmp);
        ray_sys_free(tmp);
        return r;
    }
    return ray_eval(msg);
}

/* ── public API ───────────────────────────────────────────────────── */

bool ray_journal_is_open(void) { return g_journal.fp != NULL; }

/* Whether async IPC requests are journaled (#1608).  A setting of the
 * runtime, not part of a journal: it survives .log.close, .log.roll and
 * .log.purge, and ray_runtime_destroy turns it off. */
static bool g_journal_posts = false;

bool ray_journal_posts(void) { return g_journal_posts; }
void ray_journal_set_posts(bool on) { g_journal_posts = on; }

void ray_journal_info(ray_journal_info_t* out) {
    out->open      = g_journal.fp != NULL;
    out->opened_ok = g_journal.opened_ok;
    out->mode      = g_journal.ok_mode;
    out->path      = g_journal.ok_path;
    out->bytes     = 0;
    out->bytes_ok  = true;
    if (g_journal.fp) {
        /* ftello/off_t: ftell's long is 32 bits on LLP64 and 32-bit targets */
        off_t end = -1;
        if (fseeko(g_journal.fp, 0, SEEK_END) == 0) end = ftello(g_journal.fp);
        if (end >= 0) out->bytes = (int64_t)end;
        else out->bytes_ok = false;
    }
}

bool ray_journal_in_replay(void) { return g_journal.in_replay; }

/* Where the next frame will be appended: the live log's generation and
 * byte offset.  False when nothing would be written (no journal, or a
 * replay in progress). */
bool ray_journal_position(int64_t* gen, int64_t* off) {
    if (!g_journal.fp || g_journal.in_replay) return false;
    /* An append stream that has not been written since it was opened
     * reports the start of the file on some platforms: go to the end. */
    if (fseek(g_journal.fp, 0, SEEK_END) != 0) return false;
    long pos = ftell(g_journal.fp);   /* the stream is unbuffered */
    if (pos < 0) return false;
    *gen = g_journal.log_gen;
    *off = (int64_t)pos;
    return true;
}

ray_err_t ray_journal_write_bytes(const ray_ipc_header_t* hdr,
                                  const uint8_t*          payload,
                                  int64_t                 payload_len)
{
    if (!g_journal.fp || g_journal.in_replay) return RAY_OK;
    if (!hdr || !payload || payload_len < 0) return RAY_ERR_DOMAIN;

    /* The stream is unbuffered (setvbuf _IONBF at open), so every fwrite is one
     * write(2).  A frame is header + payload: gather a small frame into one
     * buffer so it costs one syscall instead of two (the append itself is
     * ~2-3 us on a local filesystem, i.e. a third of a small sync request).
     * Large frames keep the two-call path to avoid the copy. */
    uint8_t frame[2048];
    if (payload_len >= 0 && (size_t)payload_len <= sizeof(frame) - sizeof(*hdr)) {
        memcpy(frame, hdr, sizeof(*hdr));
        if (payload_len > 0) memcpy(frame + sizeof(*hdr), payload, (size_t)payload_len);
        size_t total = sizeof(*hdr) + (size_t)payload_len;
        if (fwrite(frame, 1, total, g_journal.fp) != total) return RAY_ERR_IO;
    } else {
        if (fwrite(hdr, 1, sizeof(*hdr), g_journal.fp) != sizeof(*hdr))
            return RAY_ERR_IO;
        if (payload_len > 0 &&
            fwrite(payload, 1, (size_t)payload_len, g_journal.fp) != (size_t)payload_len)
            return RAY_ERR_IO;
    }

    if (g_journal.mode == RAY_JOURNAL_SYNC) {
        if (fflush(g_journal.fp) != 0) return RAY_ERR_IO;
#ifndef RAY_OS_WINDOWS
        if (ray_fsync_fd(fileno(g_journal.fp)) != 0) return RAY_ERR_IO;
#else
        /* FlushFileBuffers returns 0 (FALSE) on failure — surface it as an I/O
         * error like the fsync path above, so SYNC mode's durability guarantee
         * isn't silently dropped on Windows. */
        if (!ray_fsync_disabled() &&
            !FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(g_journal.fp))))
            return RAY_ERR_IO;
#endif
    }
    return RAY_OK;
}

/* Replay frames from `start_off` (bytes) to EOF.  The offset is either
 * the preamble size or the snapshot's covered length; seeking past EOF
 * just reads a clean end (a log shorter than the covered length is a
 * strict prefix of what the snapshot already holds — nothing to do). */
static ray_err_t journal_replay_from(const char*           path,
                                     int64_t               start_off,
                                     int64_t*              out_chunks,
                                     int64_t*              out_eval_errors,
                                     ray_jreplay_status_t* out_status)
{
    if (out_chunks)      *out_chunks      = 0;
    if (out_eval_errors) *out_eval_errors = 0;
    if (out_status)      *out_status      = RAY_JREPLAY_OK;

    FILE* f = fopen(path, "rb");
    if (!f) {
        if (out_status) *out_status = RAY_JREPLAY_IO;
        return RAY_ERR_IO;
    }
    if (start_off > 0 && fseek(f, (long)start_off, SEEK_SET) != 0) {
        fclose(f);
        if (out_status) *out_status = RAY_JREPLAY_IO;
        return RAY_ERR_IO;
    }

    /* The generation the log's notes must name, read from the file being
     * replayed; a log with no preamble is generation 0. */
    int64_t log_gen = 0;
    if (!jlog_gen_of(f, &log_gen)) {
        fclose(f);
        if (out_status) *out_status = RAY_JREPLAY_IO;
        return RAY_ERR_IO;
    }
    lift_notes_t notes;
    if (!lift_notes_collect(f, log_gen, &notes)) {
        fclose(f);
        if (out_status) *out_status = RAY_JREPLAY_OOM;
        return RAY_ERR_OOM;
    }

    bool prev_in_replay = g_journal.in_replay;
    g_journal.in_replay = true;

    int64_t chunks = 0;
    int64_t errs   = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;

    for (;;) {
        /* Cancellation checkpoint (per frame — no per-frame allocation live
         * yet).  A clean abort: the log is intact and partially replayed, so
         * this must NOT be treated as a truncatable BADTAIL. */
        if (ray_interrupted()) { status = RAY_JREPLAY_CANCEL; break; }

        long frame_off = ftell(f);
        ray_ipc_header_t hdr;
        size_t r = read_full(f, &hdr, sizeof(hdr));
        if (r == 0) break;                          /* clean EOF */
        if (r == SIZE_MAX)                          { status = RAY_JREPLAY_IO;      break; }
        if (r != sizeof(hdr))                       { status = RAY_JREPLAY_BADTAIL; break; }
        if (hdr.prefix  != RAY_SERDE_PREFIX)        { status = RAY_JREPLAY_BADTAIL; break; }
        if (!ray_serde_wire_version_supported(hdr.version))
                                                    { status = RAY_JREPLAY_DESER;   break; }
        if (hdr.endian  != RAY_SERDE_ENDIAN)        { status = RAY_JREPLAY_BADTAIL; break; }
        if (hdr.size <= 0 || hdr.size > 256LL*1024*1024)
                                                    { status = RAY_JREPLAY_BADTAIL; break; }

        uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)hdr.size);
        if (!buf)                                   { status = RAY_JREPLAY_OOM;     break; }
        size_t pr = read_full(f, buf, (size_t)hdr.size);
        if (pr == SIZE_MAX) { ray_sys_free(buf); status = RAY_JREPLAY_IO;      break; }
        if (pr != (size_t)hdr.size) {
            ray_sys_free(buf);
            status = RAY_JREPLAY_BADTAIL;
            break;
        }

        uint8_t* payload  = NULL;
        int64_t  pay_len  = 0;
        bool     owned    = false;
        if (!decompress_if_needed(&hdr, buf, hdr.size,
                                  &payload, &pay_len, &owned)) {
            ray_sys_free(buf);
            /* Framing was intact (header parsed OK, payload size matched);
             * "decode failed" is a content/code bug, NOT a tail truncation,
             * so do not point the operator at `truncate to recover`. */
            status = RAY_JREPLAY_DECOMP;
            break;
        }

        int64_t consumed = pay_len;
        ray_t*  msg      = ray_de_raw_version(payload, &consumed, hdr.version);
        if (owned) ray_sys_free(payload);
        ray_sys_free(buf);

        if (!msg || RAY_IS_ERR(msg)) {
            if (msg) ray_error_free(msg);   /* ray_release is a no-op on errors */
            status = RAY_JREPLAY_DESER;
            break;
        }
        /* A note is not an entry: its request, if this log holds it,
         * found it by offset. */
        if (hdr.msgtype == RAY_IPC_MSG_JNOTE) { ray_release(msg); continue; }

        /* Re-impose the sender's restricted state for THIS frame.  Without
         * this a `-U` client's writes silently elevate to full privilege
         * across crash-restart, since replay runs in the main thread with
         * no IPC connection context.  A restricted frame's trusted calls
         * run lifted only as recorded live: its note lists them, and
         * without one none does. */
        bool restricted = hdr.flags & RAY_IPC_FLAG_RESTRICTED;
        ray_t* note = restricted ? lift_notes_find(&notes, (int64_t)frame_off) : NULL;
        ray_lift_log_t lifts;
        if (restricted)
            ray_eval_lift_check(&lifts, note ? (const int64_t*)ray_data(note) + 2 : NULL,
                                note ? note->len - 2 : 0);
        /* A SYNC frame is an IPC request, sync or async (#1608), journaled
         * as it arrived: its arguments get the literal-fallback mark the
         * live request gave them (ray_ipc_mark_request_args), so a data list
         * whose head names a global that is not a function is data on replay
         * as it was live.  A .log.write entry is an ASYNC frame, evaluated
         * as written. */
        if (hdr.msgtype == RAY_IPC_MSG_SYNC) ray_ipc_mark_request_args(msg);
        ray_restrict_save_t prev_restricted;
        ray_eval_restrict_enter(restricted, &prev_restricted);
        ray_t* result = eval_one(msg);
        ray_eval_restrict_leave(&prev_restricted);
        if (restricted) ray_eval_lift_done(&lifts);
        ray_release(msg);

        if (result && RAY_IS_ERR(result)) {
            const char* code = ray_err_code(result);
            ray_esc_fprintf(stderr, "log: WARN  chunk %lld raised: %s (during replay)\n",
                    (long long)chunks, code ? code : "?");
            errs++;
            ray_error_free(result);
        } else if (result && result != RAY_NULL_OBJ) {
            ray_release(result);
        }

        chunks++;
    }

    lift_notes_free(&notes);
    fclose(f);
    g_journal.in_replay = prev_in_replay;

    if (out_chunks)      *out_chunks      = chunks;
    if (out_eval_errors) *out_eval_errors = errs;
    if (out_status)      *out_status      = status;

    if (status == RAY_JREPLAY_OK)     return RAY_OK;
    if (status == RAY_JREPLAY_CANCEL) return RAY_ERR_CANCEL;
    if (status == RAY_JREPLAY_IO ||
        status == RAY_JREPLAY_OOM) return RAY_ERR_IO;
    return RAY_ERR_DOMAIN;
}

ray_err_t ray_journal_replay(const char*           path,
                             int64_t*              out_chunks,
                             int64_t*              out_eval_errors,
                             ray_jreplay_status_t* out_status)
{
    return journal_replay_from(path, jlog_probe(path, NULL),
                               out_chunks, out_eval_errors, out_status);
}

ray_err_t ray_journal_validate(const char* path,
                               int64_t*    out_chunks,
                               int64_t*    out_valid_bytes)
{
    if (out_chunks)      *out_chunks      = 0;
    if (out_valid_bytes) *out_valid_bytes = 0;

    FILE* f = fopen(path, "rb");
    if (!f) return RAY_ERR_IO;

    /* Frames start after the generation preamble (0 on legacy logs);
     * valid_off stays an absolute file offset so truncate hints hold. */
    int64_t start = jlog_probe(path, NULL);
    if (start > 0 && fseek(f, (long)start, SEEK_SET) != 0) {
        fclose(f);
        return RAY_ERR_IO;
    }

    int64_t chunks = 0;
    int64_t valid_off = start;
    /* Reuse one growing buffer for payload reads — most logs hold
     * many small entries plus the occasional large one, so growing on
     * demand is simpler than trying to size up front. */
    uint8_t* buf = NULL;
    int64_t  cap = 0;

    for (;;) {
        ray_ipc_header_t hdr;
        size_t r = read_full(f, &hdr, sizeof(hdr));
        if (r == 0) break;                                /* clean EOF */
        if (r != sizeof(hdr))                       break;
        if (hdr.prefix  != RAY_SERDE_PREFIX)        break;
        if (!ray_serde_wire_version_supported(hdr.version)) break;
        if (hdr.endian  != RAY_SERDE_ENDIAN)        break;
        if (hdr.size <= 0 || hdr.size > 256LL*1024*1024) break;

        if (hdr.size > cap) {
            uint8_t* tmp = (uint8_t*)ray_sys_alloc((size_t)hdr.size);
            if (!tmp) break;                              /* OOM mid-validate */
            if (buf) ray_sys_free(buf);
            buf = tmp;
            cap = hdr.size;
        }
        /* Actually consume the payload bytes — fseek would silently
         * succeed past EOF and we'd over-count valid frames on a
         * truncated log. */
        if (read_full(f, buf, (size_t)hdr.size) != (size_t)hdr.size) break;

        valid_off += (int64_t)sizeof(hdr) + hdr.size;
        chunks++;
    }
    if (buf) ray_sys_free(buf);
    fclose(f);

    if (out_chunks)      *out_chunks      = chunks;
    if (out_valid_bytes) *out_valid_bytes = valid_off;
    return RAY_OK;
}

/* Open <base>.log in append mode after replay.  A fresh (empty or
 * absent) log gets the generation preamble; an existing one keeps its
 * generation (0 for a pre-#420 headerless log). */
static ray_err_t open_log_for_append(void) {
    bool fresh = true;
    {   /* portable size probe (stat is unix-only here) */
        FILE* probe = fopen(g_journal.log_path, "rb");
        if (probe) {
            if (fseek(probe, 0, SEEK_END) == 0 && ftell(probe) > 0) fresh = false;
            fclose(probe);
        }
    }
    if (!fresh) {
        jlog_probe(g_journal.log_path, &g_journal.log_gen);
    }
    g_journal.fp = fopen(g_journal.log_path, "ab");
    if (!g_journal.fp) return RAY_ERR_IO;
    if (fresh) {
        int64_t gen = jlog_fresh_gen();
        uint8_t pre[RAY_JLOG_PREAMBLE] = {0};
        memcpy(pre, RAY_JLOG_MAGIC, 8);
        memcpy(pre + 8, &gen, sizeof(gen));
        if (fwrite(pre, 1, sizeof(pre), g_journal.fp) != sizeof(pre) ||
            fflush(g_journal.fp) != 0) {
            fclose(g_journal.fp);
            g_journal.fp = NULL;
            return RAY_ERR_IO;
        }
        g_journal.log_gen = gen;
    }
    /* Disable stdio buffering: every fwrite must reach the OS buffer
     * immediately so a SIGTERM (or any non-clean shutdown) still leaves
     * the entry on disk.  Without this, the default block-buffered FILE*
     * keeps recent writes in user-space until 4 KB accumulates — a
     * silent data-loss window that defeats the whole point of -l mode.
     * In RAY_JOURNAL_SYNC mode we additionally fsync per write; here
     * we just need the bytes to leave the process. */
    setvbuf(g_journal.fp, NULL, _IONBF, 0);
    /* Open with its preamble in place: commit the identity for introspection. */
    memcpy(g_journal.ok_path, g_journal.log_path, sizeof(g_journal.ok_path));
    g_journal.ok_mode   = g_journal.mode;
    g_journal.opened_ok = true;
    return RAY_OK;
}

/* Phases 1+2 of recovery: load <base>.qdb then replay <base>.log.  Does
 * NOT open the journal for writing.  Used by -l/-L startup; NOT by the
 * .log.open verb (which opens for append only). */
ray_err_t ray_journal_recover(const char* base) {
    if (!base || !*base) return RAY_ERR_DOMAIN;

    char qdb_path[RAY_JOURNAL_PATH_MAX];
    char log_path[RAY_JOURNAL_PATH_MAX];
    if (!path_join_ext(qdb_path, sizeof(qdb_path), base, ".qdb"))
        return RAY_ERR_DOMAIN;
    if (!path_join_ext(log_path, sizeof(log_path), base, ".log"))
        return RAY_ERR_DOMAIN;

    int64_t cover_gen = 0;
    int64_t cover_len = 0;

    /* 1. Snapshot — load <base>.qdb if present. */
    if (file_exists(qdb_path)) {
        bool prev_in_replay = g_journal.in_replay;
        g_journal.in_replay = true;
        /* The snapshot is the server's own data: its lambdas keep their
         * .sys.trust marks, so a logged request that called a trusted
         * verb replays as it ran, and a stored request argument keeps its
         * literal-fallback mark, so it evaluates as it did live and as
         * log recovery gives it (see ray_serde_keep_marks). */
        bool prev_marks = ray_serde_keep_marks(true);
        ray_t* snap = ray_obj_load(qdb_path);
        ray_serde_keep_marks(prev_marks);
        g_journal.in_replay = prev_in_replay;

        if (!snap || RAY_IS_ERR(snap)) {
            const char* code = (snap && RAY_IS_ERR(snap)) ? ray_err_code(snap) : "io";
            ray_esc_fprintf(stderr, "log: ERROR  failed to load snapshot %s (%s)\n",
                    qdb_path, code ? code : "io");
            if (snap) ray_error_free(snap);
            return RAY_ERR_IO;
        }
        if (snap->type != RAY_DICT) {
            ray_esc_fprintf(stderr, "log: ERROR  snapshot %s is not a dict\n", qdb_path);
            ray_release(snap);
            return RAY_ERR_DOMAIN;
        }
        ray_t* keys = ray_dict_keys(snap);
        ray_t* vals = ray_dict_vals(snap);
        int64_t n = keys ? keys->len : 0;
        int64_t bound = 0;
        int64_t skipped = 0;
        int64_t bind_errs = 0;
        for (int64_t i = 0; i < n; i++) {
            if (!keys || keys->type != RAY_SYM) {
                fprintf(stderr, "log: WARN  snapshot key vector has type %d, expected RAY_SYM — dropping %lld bindings\n",
                        keys ? (int)keys->type : -1, (long long)(n - i));
                skipped += n - i;
                break;
            }
            int64_t sym_id = ((int64_t*)ray_data(keys))[i];
            ray_t* v = ray_list_get(vals, i);
            /* The coverage marker (#420) is snapshot metadata, not a
             * user binding — record it and keep it out of the env. */
            {
                ray_t* ks = ray_sym_str(sym_id);   /* borrowed */
                if (ks && !RAY_IS_ERR(ks) &&
                    ray_str_len(ks) == strlen(RAY_JLOG_COVER_KEY) &&
                    memcmp(ray_str_ptr(ks), RAY_JLOG_COVER_KEY,
                           strlen(RAY_JLOG_COVER_KEY)) == 0) {
                    if (v && v->type == RAY_I64 && v->len == 2) {
                        cover_gen = ((int64_t*)ray_data(v))[0];
                        cover_len = ((int64_t*)ray_data(v))[1];
                    }
                    continue;
                }
            }
            if (!v) {
                fprintf(stderr, "log: WARN  snapshot value missing for sym %lld — skipping\n",
                        (long long)sym_id);
                skipped++;
                continue;
            }
            /* MUST go through ray_env_set, NOT ray_env_bind: the former
             * flips the slot's user flag, the latter installs as builtin
             * and the value silently drops out of the next snapshot's
             * ray_env_list_user filter — silent corruption across two
             * restarts.  ray_env_set handles its own retain via
             * env_bind_global_impl, so do NOT explicitly retain here
             * (would leak one ref per binding). */
            ray_err_t e = ray_env_set(sym_id, v);
            /* A verb trusted by name: its identity includes that name. */
            if (e == RAY_OK && v->type == RAY_LAMBDA && (LAMBDA_TRUSTED(v) & 1))
                (void)ray_eval_lambda_trust(v, sym_id);
            if (e != RAY_OK) {
                fprintf(stderr, "log: WARN  snapshot bind for sym %lld failed (%d)\n",
                        (long long)sym_id, (int)e);
                bind_errs++;
                continue;
            }
            bound++;
        }
        ray_release(snap);
        ray_esc_fprintf(stderr, "log: loaded snapshot %s (%lld bound, %lld skipped, %lld errors)\n",
                qdb_path, (long long)bound, (long long)skipped, (long long)bind_errs);
        if (bind_errs > 0) {
            /* Partial state is a footgun.  The caller should treat this as
             * fatal and either restore from backup or skip the snapshot. */
            fprintf(stderr, "log: ERROR  snapshot load left env in a partially-applied state\n");
            return RAY_ERR_DOMAIN;
        }
    }

    /* 2. Log — replay <base>.log if present.  When the snapshot's
     * coverage marker names THIS log generation, its prefix is already
     * baked into the .qdb we just loaded — a crash between the .qdb
     * rename and the roll (or a failed roll that kept appending) —
     * so replay starts past the covered bytes instead of applying
     * every covered entry a second time (#420). */
    if (file_exists(log_path)) {
        int64_t log_gen = 0;
        int64_t start = jlog_probe(log_path, &log_gen);
        if (cover_gen != 0 && log_gen == cover_gen && cover_len > start) {
            fprintf(stderr,
                    "log: snapshot covers %lld bytes of %s (gen %lld) — replaying tail only\n",
                    (long long)cover_len, log_path, (long long)log_gen);
            start = cover_len;
        }
        int64_t chunks = 0, errs = 0;
        ray_jreplay_status_t status = RAY_JREPLAY_OK;
        journal_replay_from(log_path, start, &chunks, &errs, &status);
        switch (status) {
        case RAY_JREPLAY_OK: {
            ray_esc_fprintf(stderr, "log: replayed %lld entries (%lld eval errors) from %s\n",
                    (long long)chunks, (long long)errs, log_path);
            break;
        }
        case RAY_JREPLAY_BADTAIL: {
            int64_t valid_chunks = 0, valid_bytes = 0;
            ray_journal_validate(log_path, &valid_chunks, &valid_bytes);
            fprintf(stderr,
                    "log: ERROR badtail in %s after %lld entries (valid bytes = %lld)\n"
                    "log: hint: truncate the file at offset %lld to recover the\n"
                    "log:       valid prefix, then restart\n",
                    log_path, (long long)chunks,
                    (long long)valid_bytes, (long long)valid_bytes);
            return RAY_ERR_DOMAIN;
        }
        case RAY_JREPLAY_DESER:
        case RAY_JREPLAY_DECOMP: {
            fprintf(stderr,
                    "log: ERROR replay failed at chunk %lld in %s: %s — framing\n"
                    "log:       was intact so this is content/code mismatch, NOT\n"
                    "log:       tail truncation.  Do NOT truncate the log; either\n"
                    "log:       fix the version skew or restore from .qdb backup.\n",
                    (long long)chunks, log_path,
                    status == RAY_JREPLAY_DECOMP ? "decompression failed" : "deserialization failed");
            return RAY_ERR_DOMAIN;
        }
        case RAY_JREPLAY_OOM:
        case RAY_JREPLAY_IO: {
            ray_esc_fprintf(stderr, "log: ERROR replay aborted at chunk %lld in %s (%s)\n",
                    (long long)chunks, log_path,
                    status == RAY_JREPLAY_OOM ? "out of memory" : "I/O failure");
            return RAY_ERR_IO;
        }
        case RAY_JREPLAY_CANCEL: {
            /* Interrupted: the log is intact and partially applied.  Report a
             * clean abort — must NOT advise truncation like BADTAIL. */
            ray_esc_fprintf(stderr, "log: replay interrupted after %lld entries in %s "
                    "(log intact, partially applied)\n",
                    (long long)chunks, log_path);
            return RAY_ERR_CANCEL;
        }
        }
    }

    return RAY_OK;
}

/* Phase 3 + state setup: open <base>.log for append in `mode`.  Does NOT
 * load the snapshot or replay.  Used by the .log.open verb and by -l/-L
 * startup (after ray_journal_recover). */
ray_err_t ray_journal_open_append(const char* base, ray_journal_mode_t mode) {
    if (!base || !*base) return RAY_ERR_DOMAIN;
    if (g_journal.fp) return RAY_ERR_DOMAIN;   /* already open */

    size_t blen = strlen(base);
    if (blen + 5 >= sizeof(g_journal.base)) return RAY_ERR_DOMAIN;

    ray_err_t le = journal_lock(base, NULL);
    if (le != RAY_OK) return le;
    memcpy(g_journal.base, base, blen + 1);
    g_journal.mode = mode;
    if (!path_join_ext(g_journal.log_path, sizeof(g_journal.log_path), base, ".log")) {
        journal_unlock();
        return RAY_ERR_DOMAIN;
    }

    ray_err_t oe = open_log_for_append();
    if (oe != RAY_OK) journal_unlock();
    return oe;
}

ray_err_t ray_journal_open(const char* base, ray_journal_mode_t mode) {
    if (!base || !*base) return RAY_ERR_DOMAIN;
    if (g_journal.fp) return RAY_ERR_DOMAIN;   /* already open */

    /* Lock before replaying, so a second process fails before it applies
     * a log another process is still writing. */
    ray_err_t le = journal_lock(base, NULL);
    if (le != RAY_OK) return le;
    ray_err_t re = ray_journal_recover(base);
    if (re != RAY_OK) { journal_unlock(); return re; }
    /* The append step fails before it reaches the lock it already holds
     * (base too long for <base>.log): release ours. */
    ray_err_t oe = ray_journal_open_append(base, mode);
    if (oe != RAY_OK) journal_unlock();
    return oe;
}

static ray_err_t journal_close_fp(void);

ray_err_t ray_journal_close(void) {
    ray_t* why = ray_journal_take_error();   /* a snapshot error nobody took */
    if (why) ray_error_free(why);
    ray_err_t r = journal_close_fp();
    journal_unlock();
    return r;
}

/* Close the journal and forget which one it was: the next runtime's
 * .log.status reports none and its .log.purge has none to remove. */
void ray_journal_runtime_end(void) {
    (void)ray_journal_close();   /* a failure is on stderr */
    g_journal_posts     = false;
    g_journal.mode      = RAY_JOURNAL_OFF;
    g_journal.in_replay = false;
    g_journal.log_gen   = 0;
    g_journal.opened_ok = false;
    g_journal.ok_mode   = RAY_JOURNAL_OFF;
    g_journal.base[0] = g_journal.log_path[0] = g_journal.ok_path[0] = '\0';
}

static ray_err_t journal_close_fp(void) {
    if (!g_journal.fp) return RAY_OK;
    /* Check both fflush and fclose return — buffered ENOSPC slips
     * through silently otherwise and the "best-effort durability at
     * clean shutdown" promise becomes a lie.  Even on failure we null
     * the fp so the journal isn't left in a half-open zombie state. */
    int flush_rc = fflush(g_journal.fp);
    int close_rc = fclose(g_journal.fp);
    g_journal.fp = NULL;
    if (flush_rc != 0 || close_rc != 0) {
        fprintf(stderr, "log: ERROR  journal close (flush rc=%d, close rc=%d)\n",
                flush_rc, close_rc);
        return RAY_ERR_IO;
    }
    return RAY_OK;
}

/* Remove one path, tolerating ENOENT.  Sets *result to RAY_ERR_IO if an
 * existing file could not be unlinked. */
static void purge_one(const char* path, ray_err_t* result) {
    if (remove(path) != 0 && errno != ENOENT) *result = RAY_ERR_IO;
}

ray_err_t ray_journal_purge(void) {
    /* No base means no journal was ever opened in this runtime — there is
     * nothing to act on, and (unlike .log.close) we cannot derive a path. */
    if (!g_journal.base[0]) return RAY_ERR_DOMAIN;

    /* Hold the journal's lock while its files are removed: another process
     * that has it open is still writing them.  Only when the directory is
     * gone, so nobody can hold it, purge goes on without the lock. */
    bool missing = false;
    ray_err_t lock_result = journal_lock(g_journal.base, &missing);
    if (lock_result != RAY_OK && !missing) return lock_result;

    /* Close the active log FIRST: never unlink a path out from under
     * buffered writes (and Windows refuses to unlink an open file). */
    if (g_journal.fp) {
        ray_err_t close_result = journal_close_fp();
        if (close_result != RAY_OK) { journal_unlock(); return close_result; }
    }

    ray_err_t result = RAY_OK;
    char path[RAY_JOURNAL_PATH_MAX];

    /* 1. Fixed-name files: active log, snapshot, stray snapshot temp. */
    static const char* const exts[] = { ".log", ".qdb", ".qdb.tmp" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++)
        if (path_join_ext(path, sizeof(path), g_journal.base, exts[i]))
            purge_one(path, &result);

    /* 2. Rolled archives <base>.<stamp>.log live beside the base file.
     *    Split base into dir + leaf, then unlink every sibling named
     *    "<leaf>.*.log" (the leading "<leaf>." guards against a different
     *    base that merely shares a prefix). */
    const char* slash = strrchr(g_journal.base, '/');
#ifdef RAY_OS_WINDOWS
    const char* bslash = strrchr(g_journal.base, '\\');
    if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
    char dir[RAY_JOURNAL_PATH_MAX];
    const char* leaf;
    if (slash) {
        size_t dlen = (size_t)(slash - g_journal.base);
        if (dlen >= sizeof(dir)) dlen = sizeof(dir) - 1;
        memcpy(dir, g_journal.base, dlen);
        dir[dlen] = '\0';
        leaf = slash + 1;
    } else {
        dir[0] = '.'; dir[1] = '\0';
        leaf = g_journal.base;
    }
    size_t leaflen = strlen(leaf);

    DIR* d = opendir(dir);
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL) {
            const char* nm = ent->d_name;
            size_t nlen = strlen(nm);
            /* "<leaf>." prefix + non-empty stamp + ".log" suffix. The
             * length floor guarantees nm[leaflen] is in bounds and that
             * the bare active "<leaf>.log" (already removed above) is not
             * re-matched here. */
            if (nlen <= leaflen + 4) continue;
            if (strncmp(nm, leaf, leaflen) != 0 || nm[leaflen] != '.') continue;
            if (strcmp(nm + nlen - 4, ".log") != 0) continue;
            int n = snprintf(path, sizeof(path), "%s/%s", dir, nm);
            if (n <= 0 || (size_t)n >= sizeof(path)) continue;
            purge_one(path, &result);
        }
        closedir(d);
    }

    /* 3. The lock file last, while it is still held (see journal_lock).
     *    Windows cannot remove a file that is open, so it stays there. */
#ifndef RAY_OS_WINDOWS
    if (g_journal.lock_fd != RAY_FD_INVALID &&
        path_join_ext(path, sizeof(path), g_journal.base, ".lk"))
        purge_one(path, &result);
#endif

    /* 4. Reset: the journal is gone, so a later .log.open starts clean. */
    journal_unlock();
    g_journal.mode        = RAY_JOURNAL_OFF;
    g_journal.base[0]     = '\0';
    g_journal.log_path[0] = '\0';
    g_journal.opened_ok   = false;
    g_journal.ok_mode     = RAY_JOURNAL_OFF;
    g_journal.ok_path[0]  = '\0';

    return result;
}

ray_err_t ray_journal_sync(void) {
    if (!g_journal.fp) return RAY_OK;
    if (g_journal.mode == RAY_JOURNAL_SYNC) return RAY_OK;
    if (fflush(g_journal.fp) != 0) return RAY_ERR_IO;
#ifndef RAY_OS_WINDOWS
    if (ray_fsync_fd(fileno(g_journal.fp)) != 0) return RAY_ERR_IO;
#else
    if (!ray_fsync_disabled())
        FlushFileBuffers((HANDLE)_get_osfhandle(_fileno(g_journal.fp)));
#endif
    return RAY_OK;
}

/* UTC ISO-8601 with safe filename chars (no ':'). */
static void utc_stamp(char* buf, size_t bufsz) {
    time_t t = time(NULL);
    struct tm tm_;
#ifdef RAY_OS_WINDOWS
    gmtime_s(&tm_, &t);
#else
    gmtime_r(&t, &tm_);
#endif
    strftime(buf, bufsz, "%Y.%m.%dT%H.%M.%SZ", &tm_);
}

ray_err_t ray_journal_roll(void) {
    if (!g_journal.fp) return RAY_ERR_DOMAIN;

    /* Build the archive name BEFORE closing the fp — if path build
     * fails we can return without leaving the journal in a closed
     * state that ray_journal_write_bytes silently no-ops on. */
    char stamp[64];
    utc_stamp(stamp, sizeof(stamp));
    char archive[RAY_JOURNAL_PATH_MAX];
    int  n = snprintf(archive, sizeof(archive), "%s.%s.log", g_journal.base, stamp);
    if (n <= 0 || (size_t)n >= sizeof(archive)) return RAY_ERR_DOMAIN;

    /* Rolls can happen more than once during a single UTC second.  Keep the
     * readable timestamp for the common case, but never let rename() replace
     * an earlier archive when the timestamp collides. */
    for (unsigned int suffix = 1; file_exists(archive); suffix++) {
        n = snprintf(archive, sizeof(archive), "%s.%s.%u.log",
                     g_journal.base, stamp, suffix);
        if (n <= 0 || (size_t)n >= sizeof(archive)) return RAY_ERR_DOMAIN;
    }

    int flush_rc = fflush(g_journal.fp);
    int close_rc = fclose(g_journal.fp);
    g_journal.fp = NULL;
    if (flush_rc != 0 || close_rc != 0) {
        /* Don't rename a partial/possibly-corrupt log.  Try to reopen
         * for append so subsequent writes still land somewhere. */
        fprintf(stderr, "log: ERROR  roll: pre-rename flush/close failed (flush=%d close=%d)\n",
                flush_rc, close_rc);
        (void)open_log_for_append();   /* best-effort restore; fp may stay NULL */
        return RAY_ERR_IO;
    }

    if (ray_file_rename(g_journal.log_path, archive) != RAY_OK) {
        /* Rename failed but the log file is still on disk under its
         * original name.  Reopen for append so we don't silently
         * disable journaling for the rest of the process. */
        ray_esc_fprintf(stderr, "log: ERROR  roll: rename %s -> %s failed\n",
                g_journal.log_path, archive);
        (void)open_log_for_append();
        return RAY_ERR_IO;
    }

    /* Durability: the rename itself is atomic but the directory entry
     * may not survive a power loss without a parent fsync.  Best-
     * effort — log if it fails but don't abort, the rename did
     * succeed. */
    (void)ray_file_sync_dir(archive);

    return open_log_for_append();
}

/* Why the last snapshot failed, when the serializer gave a reason (its
 * code and message): .log.snapshot reports it instead of a bare code. */
static ray_t* g_snap_err;
ray_t* ray_journal_take_error(void) {
    ray_t* e = g_snap_err;
    g_snap_err = NULL;
    return e;
}

ray_err_t ray_journal_snapshot(void) {
    if (g_snap_err) { ray_error_free(g_snap_err); g_snap_err = NULL; }
    if (!g_journal.fp) return RAY_ERR_DOMAIN;

    /* Enumerate ONLY user-defined globals (slots last written via
     * ray_env_set).  Builtin function objects must NOT enter the
     * snapshot — they hold absolute pointers from the prior process
     * and would dangle on reload.  ray_env_list_user is the one-bit-
     * per-slot filter maintained by env.c. */
    int32_t cap = ray_env_global_count();
    if (cap <= 0) cap = 1;
    int64_t* sym_ids = (int64_t*)ray_sys_alloc((size_t)cap * sizeof(int64_t));
    ray_t**  vals_buf = (ray_t**) ray_sys_alloc((size_t)cap * sizeof(ray_t*));
    if (!sym_ids || !vals_buf) {
        if (sym_ids)  ray_sys_free(sym_ids);
        if (vals_buf) ray_sys_free(vals_buf);
        return RAY_ERR_OOM;
    }
    int32_t listed = ray_env_list_user(sym_ids, vals_buf, cap);

    /* #802: a binding that holds a process-local handle (any kind in
     * RAY_HANDLE_ATTRS, alone or anywhere inside a list, dict or table)
     * has no wire form: its pointer means nothing to the next
     * process.  Leave that binding out with one warning per name and save
     * the rest, so a bound handle never blocks the snapshot or the roll.
     * The probe runs with the marks kept, as the save below does. */
    int32_t kept = 0;
    bool probe_marks = ray_serde_keep_marks(true);
    /* The snapshot is the server's own data, written whole: a value bound
     * under several names is written once per name, as it always was, and
     * not charged to the budget of repeated output (#1627); the probe walks
     * it the same way. */
    bool charge = ray_serde_charge_repeats(false);
    for (int32_t i = 0; i < listed; i++) {
        if (ray_serde_holds_handle(vals_buf[i])) {
            ray_t* ks = ray_sym_str(sym_ids[i]);   /* borrowed */
            bool named = ks && !RAY_IS_ERR(ks);
            fprintf(stderr,
                    "log: WARN  snapshot skips '%.*s': it holds a process-local "
                    "handle (graph, vector index, embedding model or Datalog program)\n",
                    named ? (int)ray_str_len(ks) : 1,
                    named ? ray_str_ptr(ks) : "?");
            continue;
        }
        sym_ids[kept]  = sym_ids[i];
        vals_buf[kept] = vals_buf[i];
        kept++;
    }
    ray_serde_keep_marks(probe_marks);
    (void)ray_serde_charge_repeats(charge);

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, kept);
    if (!keys || RAY_IS_ERR(keys)) {
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys);
        ray_sys_free(sym_ids); ray_sys_free(vals_buf);
        return RAY_ERR_OOM;
    }
    ray_t* vals = ray_list_new(kept);
    if (!vals || RAY_IS_ERR(vals)) {
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals);
        ray_release(keys);
        ray_sys_free(sym_ids); ray_sys_free(vals_buf);
        return RAY_ERR_OOM;
    }
    for (int32_t i = 0; i < kept; i++) {
        /* ray_vec_append returns an error sentinel on failure but the
         * input `keys` was either mutated in place (rc==1, no cow) or
         * cow'd and released internally — either way the caller still
         * owns the original pointer which is now stale.  Take the
         * pre-call pointer so we can release whichever survived. */
        ray_t* prev_keys = keys;
        keys = ray_vec_append(keys, &sym_ids[i]);   /* plain: keeps the input for its own failure path (#1864) */
        if (RAY_IS_ERR(keys)) {
            ray_error_free(keys);
            ray_release(prev_keys);
            ray_release(vals);
            ray_sys_free(sym_ids); ray_sys_free(vals_buf);
            return RAY_ERR_OOM;
        }
        ray_t* prev_vals = vals;
        vals = ray_list_append(vals, vals_buf[i]);   /* plain: keeps the input for its own failure path (#1864) */
        if (RAY_IS_ERR(vals)) {
            ray_error_free(vals);
            ray_release(prev_vals);
            ray_release(keys);
            ray_sys_free(sym_ids); ray_sys_free(vals_buf);
            return RAY_ERR_OOM;
        }
    }
    ray_sys_free(sym_ids);
    ray_sys_free(vals_buf);

    /* Coverage marker (#420): record which live-log prefix this snapshot
     * already contains, so recovery can skip it when a crash (or a failed
     * roll) leaves that log next to the fresh .qdb.  Captured before the
     * .qdb rename so the marker can only under-cover, never over-cover:
     * an entry logged after this point replays as tail. */
    if (g_journal.log_gen != 0) {
        fflush(g_journal.fp);
        long pos = ftell(g_journal.fp);
        if (pos >= RAY_JLOG_PREAMBLE) {
            int64_t marker[2] = { g_journal.log_gen, (int64_t)pos };
            ray_t* mv = ray_vec_from_raw(RAY_I64, marker, 2);
            if (!mv || RAY_IS_ERR(mv)) {
                if (mv) ray_error_free(mv);
                ray_release(keys);
                ray_release(vals);
                return RAY_ERR_OOM;
            }
            int64_t mk = ray_sym_intern(RAY_JLOG_COVER_KEY,
                                        (int64_t)strlen(RAY_JLOG_COVER_KEY));
            ray_t* prev_keys = keys;
            keys = ray_vec_append(keys, &mk);   /* plain: keeps the input for its own failure path (#1864) */
            if (RAY_IS_ERR(keys)) {
                ray_error_free(keys);
                ray_release(prev_keys);
                ray_release(vals);
                ray_release(mv);
                return RAY_ERR_OOM;
            }
            ray_t* prev_vals = vals;
            vals = ray_list_append(vals, mv);   /* plain: keeps the input for its own failure path (#1864) */
            ray_release(mv);
            if (RAY_IS_ERR(vals)) {
                ray_error_free(vals);
                ray_release(prev_vals);
                ray_release(keys);
                return RAY_ERR_OOM;
            }
        }
    }

    ray_t* snap = ray_dict_new(keys, vals);
    if (!snap || RAY_IS_ERR(snap)) {
        if (snap && RAY_IS_ERR(snap)) ray_error_free(snap);
        return RAY_ERR_OOM;
    }

    char qdb_path[RAY_JOURNAL_PATH_MAX];
    char qdb_tmp[RAY_JOURNAL_PATH_MAX];
    if (!path_join_ext(qdb_path, sizeof(qdb_path), g_journal.base, ".qdb") ||
        !path_join_ext(qdb_tmp,  sizeof(qdb_tmp),  g_journal.base, ".qdb.tmp")) {
        ray_release(snap);
        return RAY_ERR_DOMAIN;
    }

    /* ray_obj_save writes prefix-headered bytes (same wire framing).  The
     * lambdas keep their .sys.trust marks and stored request arguments
     * their literal-fallback marks, which recovery restores. */
    bool prev_marks = ray_serde_keep_marks(true);
    bool prev_charge = ray_serde_charge_repeats(false);
    ray_err_t e = ray_obj_save_ex(snap, qdb_tmp, &g_snap_err);
    (void)ray_serde_charge_repeats(prev_charge);
    ray_serde_keep_marks(prev_marks);
    ray_release(snap);
    if (e != RAY_OK) {
        /* Don't leave a half-written .qdb.tmp behind to confuse the
         * next snapshot or the operator. */
        remove(qdb_tmp);
        return e;
    }

    if (ray_file_rename(qdb_tmp, qdb_path) != RAY_OK) {
        remove(qdb_tmp);
        return RAY_ERR_IO;
    }
    /* Parent-dir fsync: rename(2) is atomic but the directory entry
     * isn't durable across a power loss without it.  Best-effort. */
    (void)ray_file_sync_dir(qdb_path);

    return ray_journal_roll();
}
