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


/*
 * The equivalence pass's rule (test/main.c, equiv_groups).  The pass reruns
 * a test with every save forced to generation 2 and ray_test_equiv_pass()
 * true; a test that reaches neither does the same work twice.  So the pass
 * leaves out the C tests of its groups that equiv_keep does not name (the
 * stress groups always keep it) and the saving .rfl files equiv_noop_rfl
 * names.  The lists come from a run: each test the normal pass sees reach
 * a generation-2 save decision or ray_test_equiv_pass() (counted in memory
 * that forked children share) keeps its rerun.  The normal pass checks
 * that every left-out test still reaches neither and fails it, saying
 * which, when it does: add a new test that saves to equiv_keep when it
 * fails so; drop a .rfl file from equiv_noop_rfl the same way.
 */

#define _DEFAULT_SOURCE   /* MAP_ANONYMOUS on glibc */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* MAP_ANONYMOUS */
#endif
#include "test.h"
#include "store/col.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

/* C tests of the pass's groups that keep their rerun (name without equiv/). */
const char* const equiv_keep[] = {
    "idxlazy/after_mutation",
    "idxlazy/budget",
    "idxlazy/cancel",
    "idxlazy/derived_never",
    "idxlazy/eq_range",
    "idxlazy/first_use",
    "idxlazy/gen2",
    "idxlazy/not_persisted",
    "idxlazy/not_wanted",
    "idxlazy/nulls_never",
    "idxlazy/oom",
    "idxlazy/out_of_range",
    "idxlazy/reload_bounded",
    "idxlazy/timestamp",

    "lang/eval/hoisted_do_parted_prune",
    "lang/eval/insert_parted_e2e",
    "lang/eval/insert_parted_errors",
    "lang/eval/insert_parted_inplace",
    "lang/eval/insert_parted_inplace_rollback",
    "lang/eval/insert_parted_inplace_text_nulls",
    "lang/eval/insert_parted_key_types",
    "lang/eval/insert_parted_physical_types",
    "lang/eval/insert_parted_rollover",
    "lang/eval/part_skip_date_part",
    "lang/eval/parted_list_column",
    "lang/eval/restricted_query_mapped",
    "lang/eval/select_partition_key_temporal_int",
    "lang/select/derived_key_file_chunks",
    "lang/select/derived_key_fused_passes",
    "lang/select/derived_key_hash_collisions",
    "lang/select/derived_key_two_pass",

    "link/attach_rejects_parted_target",
    "link/deref_rejects_parted_after_rebind",
    "link/dotted_resolve_propagates_parted_error",
    "link/parted_load_propagates",
    "link/vm_eval_propagates_parted_error",

    "splay/atomic_generation_publish",
    "splay/csv_quote_mode_per_file",
    "splay/csv_symfile_order",
    "splay/empty_sym_table_roundtrip",
    "splay/generation_first_write_keeps_others",
    "splay/generation_first_write_removed",
    "splay/generation_invalid_manifest",
    "splay/generation_io_failures",
    "splay/generation_keeps_only_current",
    "splay/generation_prune_unlinks_symlink",
    "splay/generation_prune_unlinks_symlink_entry",
    "splay/generation_reader_interrupted",
    "splay/generation_reader_races",
    "splay/generation_retry_releases_domain",
    "splay/generation_writer_exit",
    "splay/has_nulls_roundtrip",
    "splay/load_bad_sym_path",
    "splay/load_col_path_too_long",
    "splay/load_corrupt_col_name",
    "splay/load_missing_col_file",
    "splay/load_str_pool_heap",
    "splay/per_column_symfiles",
    "splay/per_table_symfile_vocab",
    "splay/read_splayed_roundtrip",
    "splay/resolution_explicit_wins",
    "splay/resolution_order_independence",
    "splay/restart_reload_divergent",
    "splay/save_bulk_with_sym_path",
    "splay/save_col_path_too_long",
    "splay/save_staged_bulk_defers_sym_flush",
    "splay/save_sweeps_stale",
    "splay/save_sym_error",
    "splay/save_symfile_appends",
    "splay/save_symfile_held_torn_tail",
    "splay/selfdescribing_schema",
    "splay/shared_symfile_identity",
    "splay/sym_col_name_allowed",
    "splay/torn_write_heals",
    "splay/trace_fresh_load",
    "splay/trace_missing_col",
    "splay/trace_valid_dir",
    "splay/untrusted_attrs_masked",
    "splay/validate_sym_corrupt",
    "splay/validate_sym_no_sym_cols",

    "store/part_open",
    "store/parted_append_case_alias",
    "store/parted_append_durable",
    "store/parted_append_final_path",
    "store/parted_append_historical_schema",
    "store/parted_append_historical_schema_ok",
    "store/parted_append_keeps_shared_root",
    "store/parted_append_late_cleanup",
    "store/parted_append_lock_churn",
    "store/parted_append_long_root_reason",
    "store/parted_append_name_too_long",
    "store/parted_append_placed_rollback",
    "store/parted_append_root_faults",
    "store/parted_append_stage_component",
    "store/parted_append_staged_children",
    "store/parted_append_stream_component",
    "store/parted_append_strict_siblings",
    "store/parted_append_target_unreadable",
    "store/parted_cache_gc",
    "store/parted_live_domain_open",
    "store/parted_missing_symfile",
    "store/parted_rebuilt_splayed_without_gc",
    "store/parted_rebuilt_symbols",
    "store/parted_rebuilt_without_gc",
    "store/parted_rebuilt_write_without_gc",
    "store/parted_remount_reuse",
    "store/parted_symfile_name_in_error",
    "store/parted_tables",
    "store/read_splayed_bad_sym",
    "store/splay_append_durable",
    "store/splay_dict_column_roundtrip",
    "store/splay_empty_list_column_roundtrip",
    "store/splay_load_sym_missing",
    "store/splay_load_with_sym",
    "store/splay_open_roundtrip",
    "store/splay_save_preflight",
    "store/splay_short_strv_roundtrip",
    "store/splay_str_column_roundtrip",
    "store/staged_bulk_no_hash",
    NULL,
};

/* .rfl files the pass would rerun (they name a save form) that reach
 * neither: their rerun is left out. */
const char* const equiv_noop_rfl[] = {
    "rfl/agg/count_distinct_extras",
    "rfl/agg/first_last_positional",
    "rfl/agg/keyless_quantile_storage",
    "rfl/agg/timespan_rank_storage",

    "rfl/group/parted_group_str_key",
    "rfl/group/parted_i64_sum_partial",
    "rfl/group/parted_keyless_affine_i64_avg",
    "rfl/group/parted_timespan_sum_partial",
    "rfl/group/parted_wide_i64_avg",
    "rfl/group/strlen_staged",

    "rfl/io/csv_timespan_compressed",
    "rfl/io/json",

    "rfl/lang/deep_values",
    "rfl/lang/shared_values",

    "rfl/query/agg_run_arg_decode_3164",
    "rfl/query/free_vector_file_vocab",
    "rfl/query/grouped_parted_wide",
    "rfl/query/in_narrow_atom",
    "rfl/query/keyless_deep_vec_3444",
    "rfl/query/keyless_eval_collection_3274",
    "rfl/query/parsed_take_decode_3281",
    "rfl/query/parted_gen2_differential",
    "rfl/query/quoted_eval_decode_3315",
    "rfl/query/where_cast_bound",
    "rfl/query/where_lits_enc_2274",
    "rfl/query/wide_filter_3205",

    "rfl/storage/compress_aware",
    "rfl/storage/compress_float",
    "rfl/storage/compress_guid_append",
    "rfl/storage/compress_guid_v2",
    "rfl/storage/compress_index",
    "rfl/storage/compress_str",
    "rfl/storage/compress_timespan",
    "rfl/storage/splay_schema_reason",
    "rfl/storage/splayed_str_slice_pool",
    "rfl/storage/str_unique_splay",

    "rfl/store/col_format_generation",
    "rfl/store/sym_part_persist",
    "rfl/store/sym_unique_persist",
    "rfl/store/symfile_external_growth",

    "rfl/strop/like_pattern_type",

    "rfl/system/parse_read_messages",
    "rfl/system/part_prune_by_if_key",
    "rfl/system/part_prune_cast_bound",
    "rfl/system/part_prune_empty_in",
    "rfl/system/part_prune_grouped_ts",
    "rfl/system/part_prune_if_named_column",
    "rfl/system/part_prune_if_string",
    "rfl/system/part_prune_impure_by_key",
    "rfl/system/part_prune_rowlocal",
    "rfl/system/reserved_namespace",

    "rfl/temporal/time_point_arith",
    "rfl/temporal/timespan_storage",
    NULL,
};

/* The driver's two reach counters (test/main.c, g_reach), fresh and zero:
 * on POSIX in memory that the calling process's fork()ed children share,
 * so a save they make counts too.  NULL when they cannot be mapped. */
_Atomic(uint64_t)* equiv_reach_map(void) {
#if defined(_WIN32)
    static _Atomic(uint64_t) mem[2];   /* no fork() */
    return mem;
#else
    void* m = mmap(NULL, 2 * sizeof(_Atomic(uint64_t)), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    return m == MAP_FAILED ? NULL : (_Atomic(uint64_t)*)m;
#endif
}

/* ─── Misclassified on purpose ────────────────────────────────────── */
/* Registered as a group of the pass that equiv_keep does not name, and
 * listed only under RAY_TEST_EQUIV_STANDIN, which equiv_rule/misclassified
 * sets: each but _quiet reaches what the pass changes, directly or from a
 * fork()ed child, so the normal pass must fail it. */
static bool standin_decide(void) {   /* one generation-2 save decision */
    return ray_col_resolve_type_needs_dest(RAY_COMPRESS_ABSENT, RAY_I64);
}
static test_result_t test_standin_quiet(void) { PASS(); }
static test_result_t test_standin_save(void) { (void)standin_decide(); PASS(); }
static test_result_t test_standin_flag(void) { (void)ray_test_equiv_pass(); PASS(); }
#if !defined(_WIN32)
/* The child only calls the hook (no heap, no runtime) and _exits. */
static test_result_t standin_fork(bool save) {
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) FAIL("fork failed");
    if (pid == 0) {
        if (save) (void)standin_decide();
        else (void)ray_test_equiv_pass();
        _exit(0);
    }
    int st = 0;
    TEST_ASSERT_TRUE(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    PASS();
}
static test_result_t test_standin_fork_save(void) { return standin_fork(true); }
static test_result_t test_standin_fork_flag(void) { return standin_fork(false); }
#else
static test_result_t test_standin_fork_save(void) { SKIP("fork: POSIX only"); }
static test_result_t test_standin_fork_flag(void) { SKIP("fork: POSIX only"); }
#endif

const test_entry_t equiv_rule_standin_entries[] = {
    { "equiv_rule/standin_quiet",     test_standin_quiet,     NULL, NULL },
    { "equiv_rule/standin_save",      test_standin_save,      NULL, NULL },
    { "equiv_rule/standin_flag",      test_standin_flag,      NULL, NULL },
    { "equiv_rule/standin_fork_save", test_standin_fork_save, NULL, NULL },
    { "equiv_rule/standin_fork_flag", test_standin_fork_flag, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};

#if !defined(_WIN32)
/* Run this binary with args (argv[0] included), TMPDIR=tmpdir,
 * RFL_ROOT=rfl_root and the stand-ins listed; stdout and stderr both to out.
 * The exit status, or -1. */
static int standin_run(const char* tmpdir, const char* rfl_root, const char* const* args,
                       const char* out) {
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int o = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || dup2(o, 1) < 0 || dup2(o, 2) < 0) _exit(126);
        if (setenv("TMPDIR", tmpdir, 1) || setenv("RFL_ROOT", rfl_root, 1) ||
            setenv("RAY_TEST_EQUIV_STANDIN", "1", 1)) _exit(126);
        execv(args[0], (char* const*)args);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

#endif

/* A test the rule leaves out fails in the normal pass, with the reason,
 * when it reaches a generation-2 save decision or ray_test_equiv_pass(),
 * also from a fork()ed child, serially and in -j workers; one that reaches
 * neither passes, and none of them gets an equiv/ rerun. */
static test_result_t test_misclassified(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another TMPDIR: POSIX only");
#else
    char base[1024], rfl[1024], dir[1024], fx[1024], out[1024];
    TEST_PATHF(base, "%s/equiv_rule", ray_test_tmp_root());
    TEST_PATHF(rfl, "%s/rfl", base);
    TEST_PATHF(dir, "%s/tmp", base);
    TEST_PATHF(fx, "%s/one.rfl", rfl);
    TEST_PATHF(out, "%s/out.log", base);
    (void)ray_test_rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(rfl), 0);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    FILE* f = fopen(fx, "wb");   /* the runner wants a non-empty .rfl root */
    TEST_ASSERT_TRUE(f != NULL);
    fputs("(+ 1 1) -- 2\n", f);
    fclose(f);

    static const struct { const char* name; const char* why; } want[] = {
        { "equiv_rule/standin_quiet",     NULL },
        { "equiv_rule/standin_save",      "reached 1 generation-2 save decision:" },
        { "equiv_rule/standin_flag",      "called ray_test_equiv_pass() 1 time:" },
        { "equiv_rule/standin_fork_save", "reached 1 generation-2 save decision:" },
        { "equiv_rule/standin_fork_flag", "called ray_test_equiv_pass() 1 time:" },
    };
    static const char* const tail = "add it to equiv_keep in test/test_equiv_rule.c";
    static char log[65536];
    const char* self = test_self_exe();
    for (int jobs = 1; jobs <= 2; jobs++) {
        const char* args[] = { self, "-f", "equiv_rule/standin_", "-j", jobs == 1 ? "1" : "2", NULL };
        int rc = standin_run(dir, rfl, args, out);
        f = fopen(out, "rb");
        TEST_ASSERT_TRUE(f != NULL);
        size_t n = fread(log, 1, sizeof log - 1, f);
        bool complete = feof(f) && !ferror(f);
        fclose(f);
        log[n] = '\0';
        TEST_ASSERT_TRUE(complete);
        /* Remove just the replay files this deliberately failing run wrote. */
        for (char* p = log; (p = strstr(p, " --replay ")); ) {
            p += strlen(" --replay ");
            char* end = strchr(p, '\n');
            TEST_ASSERT_TRUE(end != NULL);
            *end = '\0';
            TEST_ASSERT_EQ_I(unlink(p), 0);
            *end = '\n';
            p = end;
        }
        TEST_ASSERT_FMT(rc == 1, "-j %d: status %d, want 1", jobs, rc);
        for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
            char expected[512];
            snprintf(expected, sizeof expected, "  %-52s  %s%s%s", want[i].name,
                     want[i].why ? "FAIL\n        left out of the equivalence pass, but it " : "PASS ",
                     want[i].why ? want[i].why : "", want[i].why ? " its rerun can differ, so " : "");
            const char* found = strstr(log, expected);
            TEST_ASSERT_FMT(found && (!want[i].why || !strncmp(found + strlen(expected), tail, strlen(tail))),
                            "-j %d: missing result or wrong reason for %s, expected %s",
                            jobs, want[i].name, expected);
        }
        TEST_ASSERT_FMT(!strstr(log, "equiv/equiv_rule/"), "-j %d: a stand-in got an equiv/ rerun", jobs);
        TEST_ASSERT_FMT(strstr(log, "equivalence pass: 5 reruns left out"),
                        "-j %d: the summary does not count the 5 left-out reruns", jobs);
        TEST_ASSERT_FMT(strstr(log, "1 of 5 passed (0 skipped, 4 failed)"),
                        "-j %d: the summary does not show 1 of 5 passed, 4 failed", jobs);
    }
    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

const test_entry_t equiv_rule_entries[] = {
    { "equiv_rule/misclassified", test_misclassified, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
