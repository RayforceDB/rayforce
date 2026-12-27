#ifndef RAY_PARQUET_H
#define RAY_PARQUET_H

#include <rayforce.h>

/* Flat Parquet reader. All implementation and codecs are dependency-free.
 * A reader owns its mapping and reusable page buffers. next() returns an
 * OWNED table, independent of the reader; NULL means EOF. Errors are owned.
 * columns is a borrowed SYM vector (NULL = all). No file data is decoded at
 * open. batch_rows bounds rows per returned table, not compressed page size.
 * Public reader calls stay on the opening thread. next() may dispatch
 * independent column cursors to the native pool and joins before returning. */
typedef struct ray_parquet ray_parquet_t;
ray_t* ray_parquet_open(const char* path, ray_t* columns, int64_t batch_rows,
                        ray_parquet_t** out);
ray_t* ray_parquet_next(ray_parquet_t* reader);
/* Inclusive integer range; applies exact filtering as well as conservative
 * row-group/page pruning and equality Bloom probes. Configure once, before
 * next(). Filter column need not be projected. Signed integer columns only. */
ray_t* ray_parquet_range(ray_parquet_t* reader, int64_t column, int64_t lo, int64_t hi);
int64_t ray_parquet_groups_skipped(const ray_parquet_t* reader);
/* Counters are cumulative; pages count physical column data pages bypassed
 * during interval pruning. bloom_skipped is a subset of groups_skipped. */
int64_t ray_parquet_pages_skipped(const ray_parquet_t* reader);
int64_t ray_parquet_bloom_skipped(const ray_parquet_t* reader);
int64_t ray_parquet_parallel_batches(const ray_parquet_t* reader);
void   ray_parquet_close(ray_parquet_t* reader);
ray_t* ray_parquet_metadata(const char* path);
/* options: NULL, projected SYM column names, or {columns, types, range, strict}.
 * types covers the full file schema. SYM text uses a private refcounted domain. */
ray_t* ray_parquet_read(const char* path, ray_t* options);
/* Native imports return an owned row-count atom/error and publish a NEW
 * destination after writes complete. Typed schemas are positional SYM vectors;
 * SYM encodes text, integer widths are checked, and raw integer temporal values
 * require explicit UNIX_DATE/UNIX_SECONDS/UNIX_MILLIS/UNIX_MICROS/UNIX_NANOS.
 * Annotated DATE/TIMESTAMP retain their declared units. NULL uses file types.
 * An options dictionary may supply types, rows (1..1048576) and strict. Strict
 * mode rejects decoded null/value collisions and invalid annotated UTF-8. */
ray_t* ray_parquet_splayed_typed(const char* path, const char* dir, ray_t* types);
ray_t* ray_parquet_parted_typed(const char* path, const char* root, const char* table, ray_t* types);
/* The same for several files, concatenated in order into one table: partitions
 * continue across files, symbols share one vocabulary, and the files must have
 * the same columns and native types. */
ray_t* ray_parquet_parted_files(const char* const* paths, size_t npaths, const char* root, const char* table, ray_t* types);
ray_t* ray_parquet_splayed(const char* path, const char* dir);
ray_t* ray_parquet_parted(const char* path, const char* root, const char* table);

/* Flat Parquet writer (src/io/parquet_write.c): writes an I64/F64/STR table
 * to `path` as OPTIONAL INT64/DOUBLE/BYTE_ARRAY columns, uncompressed
 * DATA_PAGE V1 pages with PLAIN values and RLE definition levels, row groups
 * of at most group_rows rows and pages of at most page_rows rows. Borrows
 * table; answers an owned row-count atom or error. The file is written to
 * its own temp file `<path>.<pid>.<seq>.tmp` (created with O_EXCL) and
 * published by rename: a failure leaves an existing path as it was and
 * removes only that temp file. INT64_MIN, F64 NaN/infinity and empty STR cells
 * are written as nulls. */
ray_t* ray_parquet_write(ray_t* table, const char* path, int64_t group_rows, int64_t page_rows);
ray_t* ray_parquet_write_fn(ray_t** args, int64_t n);
/* Strict UTF-8 (no overlongs, surrogates, or code points above U+10FFFF). */
bool ray_parquet_utf8_valid(const uint8_t* p, size_t n);

/* Raw Snappy block (Parquet framing). Exact input/output lengths required.
 * Exposed internally for codec regression tests. */
bool ray_parquet_snappy(const uint8_t* src, size_t len, uint8_t* dst, size_t size);

/* Raw LZ4 block (Parquet LZ4_RAW), and Hadoop-framed LZ4 (Parquet's LZ4):
 * exact input/output lengths required. Exposed for codec regression tests. */
bool ray_parquet_lz4(const uint8_t* src, size_t len, uint8_t* dst, size_t size);
bool ray_parquet_lz4_hadoop(const uint8_t* src, size_t len, uint8_t* dst, size_t size);

/* Test seams: the nth coarse checkpoint of an optional-page certification
 * scan requests an interrupt, and the last scan's certified level count
 * shows how far it ran. Debug builds only. */
#if defined(DEBUG)
void    ray_parquet_test_cert_interrupt_after(int64_t nth);
int64_t ray_parquet_test_cert_levels(void);
/* Test hook: off, a large row group is one unit of the partitioned import
 * again (the whole group read by one task), for the differential checks. */
void    ray_parquet_test_slices(bool on);
/* The slice units the partitioned imports planned since the hook was last set. */
int64_t ray_parquet_test_sliced(void);
void    ray_parquet_test_delta_interrupt_after(int64_t nth);
int64_t ray_parquet_test_delta_values(void);
void    ray_parquet_test_import_seam(int64_t col, int64_t* mode, int64_t* encoding, int64_t* grouped);
/* Test seam: on, a failed import keeps its staging directory, as if its
 * removal failed, so the error names it. */
void    ray_parquet_test_unstage_keep(bool keep);
/* Test seam: on, a publication fails its destination's directory sync after
 * the rename, so the import answers an error with its output in place. */
void    ray_parquet_test_publish_sync_fail(bool fail);
/* Test seam: the nth I/O step of the next .parquet.write (each write, then
 * flush, close, sync re-open, fsync, rename) fails with EIO (0 = off); the
 * seam disarms once it fires, and _site names the step it fired at
 * ("write", "flush", "close", "open", "sync", "rename"; NULL if it did not). */
void    ray_parquet_test_write_fail_after(int64_t nth);
const char* ray_parquet_test_write_fail_site(void);
#endif

/* Returns NULL for a non-Parquet source; otherwise an owned table/error.
 * complete=true means a streaming aggregate already answered the query. */
ray_t* ray_parquet_select_source(ray_t* source, ray_t* query, bool* complete);
/* A .parquet.scan descriptor (a dict holding .parquet.source) as the
 * table it reads, or its row count from the footer: an owned table, atom or
 * error; NULL for any other value.  The type test is inline, so a verb
 * pays one compare for a value that is no dict; the _dict forms take a
 * dict and recognise the key by symbol id, allocating nothing for an
 * ordinary one. */
ray_t* ray_parquet_dict_source_table(ray_t* dict);
ray_t* ray_parquet_dict_source_rows(ray_t* dict);
static inline ray_t* ray_parquet_source_table(ray_t* source) {
    return source && source->type == RAY_DICT ? ray_parquet_dict_source_table(source) : NULL;
}
static inline ray_t* ray_parquet_source_rows(ray_t* source) {
    return source && source->type == RAY_DICT ? ray_parquet_dict_source_rows(source) : NULL;
}
ray_t* ray_parquet_scan_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_read_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_metadata_fn(ray_t* path);
ray_t* ray_parquet_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_parted_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_each_fn(ray_t** args, int64_t n);

#endif
