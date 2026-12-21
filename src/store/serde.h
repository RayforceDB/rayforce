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

#ifndef RAY_SERDE_H
#define RAY_SERDE_H

#include <rayforce.h>

/* Wire format prefix */
#define RAY_SERDE_PREFIX 0xcefadefa

/* Wire format version.  Bumped whenever the on-the-wire layout of any
 * serialized value changes (e.g. a new field is added to the atom
 * record) so a peer running older code detects the mismatch and
 * rejects the payload instead of silently mis-parsing.  Decoupled from
 * RAY_VERSION_MAJOR on purpose: API version and wire version evolve
 * independently.
 *
 *   Version 2 — atoms: type(1) + value-bytes.
 *   Version 3 — atoms: type(1) + flags(1) + value-bytes.  `flags` bit 0
 *               carries the typed-null marker so (de (ser 0Nl)) round-
 *               trips (previously decoded as ray_i64(0) and dropped the
 *               null bit).
 *   Version 4 — errors: code(8) + message-length(1) + message bytes, so IPC
 *               callers receive the diagnostic text as well as its code.
 *
 *   Not a version: an error record may carry the frames of the server
 *   that raised it (#1789).  Byte 7 of its code field, always zero
 *   before, is then 0x01 and a trace record follows the message (the
 *   layout is in serde.c, ser_error_trace).  A server writes one only to
 *   a client that advertised RAY_IPC_CAP_ETRACE in the handshake, so a
 *   peer that does not know it never receives one; .ser, saved objects
 *   and the journal never write it. */
#define RAY_SERDE_WIRE_VERSION_MIN 3
#define RAY_SERDE_ERROR_MESSAGE_VERSION 4
#define RAY_SERDE_WIRE_VERSION 4

static inline bool ray_serde_wire_version_supported(uint8_t version) {
    return version >= RAY_SERDE_WIRE_VERSION_MIN &&
           version <= RAY_SERDE_WIRE_VERSION;
}

/* Wire-only null marker (not a valid ray_t type) */
#define RAY_SERDE_NULL 126

/* Byte order marker written into ray_ipc_header_t.endian (0 = little, 1 = big).
 * The payload is native-endian column bytes, so a peer rejects any frame whose
 * byte order differs from its own rather than silently mis-ordering values. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define RAY_SERDE_ENDIAN 1
#else
#define RAY_SERDE_ENDIAN 0
#endif

typedef struct ray_ipc_header_t {
    uint32_t prefix;     /* RAY_SERDE_PREFIX */
    uint8_t  version;    /* RAY_SERDE_WIRE_VERSION */
    uint8_t  flags;      /* 0 */
    uint8_t  endian;     /* 0 = little */
    uint8_t  msgtype;    /* 0 = async, 1 = sync, 2 = response */
    int64_t  size;       /* payload size in bytes */
} ray_ipc_header_t;

_Static_assert(sizeof(ray_ipc_header_t) == 16, "ipc header must be 16 bytes");

/* Calculate serialized size of an object (excluding IPC header) */
int64_t ray_serde_size(ray_t* obj);

/* Serialize object into buffer. Returns bytes written, 0 on error.
 * Buffer must have at least ray_serde_size(obj) bytes. */
int64_t ray_ser_raw(uint8_t* buf, ray_t* obj);

/* An error record carries the error's own message (ray_err_msg), fixed
 * when the error was made: the size pass and the write pass agree on it
 * whatever is raised between them. */

/* Deserialize object from buffer. Returns reconstructed ray_t*.
 * *len is updated to reflect bytes consumed. */
ray_t*  ray_de_raw(uint8_t* buf, int64_t* len);
/* The dedupe scratch of decoding a sym vector of n cells: slot count and
 * bytes, in 64 bits; false when the bytes exceed `limit` (SIZE_MAX for the
 * target's own decode), so a 32-bit size never wraps (#2647). */
bool    ray_serde_sym_scratch(uint64_t n, uint64_t limit, uint64_t* cap, uint64_t* bytes);

/* Decode a raw payload using the record layout associated with its header.
 * Needed by journals, which may contain frames written before a wire-format
 * upgrade. */
ray_t*  ray_de_raw_version(uint8_t* buf, int64_t* len, uint8_t version);

/* Top-level: serialize to U8 vector with IPC header */
ray_t*  ray_ser(ray_t* obj);

/* Top-level: deserialize from U8 vector (validates IPC header) */
ray_t*  ray_de(ray_t* bytes);

/* After ray_serde_size() returned < 0: the error code of the encoded column
 * whose decode failed (its message is in ray_error_msg()), or NULL when the
 * object was simply not serializable. */
const char* ray_serde_fail_code(void);
void ray_serde_fail_clear(void);              /* call before ray_serde_size */
/* That refusal as an error (its code and message), or NULL when the size
 * pass left none. */
ray_t* ray_serde_fail_error(void);

/* True when obj, or anything the serializer would walk inside it (list
 * items, dict keys and values, table columns, ...), is a process-local
 * handle: a graph, a vector index or a Datalog program.  Such a value has
 * no wire form, so ray_ser refuses it; the journal snapshot uses this to
 * leave the binding out instead of failing as a whole. */
bool ray_serde_holds_handle(ray_t* obj);

/* While on, an error record carries the trace record of the frames hung on
 * the error (ray_err_trace): the IPC reply to a client that asked for
 * them.  Off by default, per thread; returns the previous setting. */
bool ray_serde_error_trace(bool on);

/* How many error records with a message this thread has read so far.  The
 * REPL compares it around a statement: an error that came from a server
 * names the server's bindings, not this process's. */
uint64_t ray_serde_errors_read(void);

/* Whether the server-internal marks are written and read, on this thread:
 * a lambda's .sys.trust mark, and a list's literal-fallback mark (a request
 * argument a handler stored, which evaluates to itself).  Off by default, so
 * ser/de, IPC and journal entries never carry them: a frame from anywhere
 * else cannot mark a value.  The journal turns it on around writing and
 * loading its snapshot, the server's own data, so a snapshot recovers what
 * the log recovers.  Returns the previous setting. */
bool ray_serde_keep_marks(bool on);

/* Whether the size pass charges a value's repeated parts to the budget of
 * repeated output (#1627), on this thread.  On by default.  The trusted
 * local writers that write the whole environment (the journal snapshot,
 * and its handle probe) turn it off: a value bound under several names is
 * saved as it is, whatever its size.  Returns the previous setting. */
bool ray_serde_charge_repeats(bool on);

/* File I/O: save/load any object in binary format */
ray_err_t ray_obj_save(ray_t* obj, const char* path);
/* ray_obj_save; when the serializer refuses obj, *err (if non-NULL)
 * receives its error (its code and message), owned by the caller. */
ray_err_t ray_obj_save_ex(ray_t* obj, const char* path, ray_t** err);
ray_t*    ray_obj_load(const char* path);

#endif /* RAY_SERDE_H */
