# Tracing probe-driven scan read-ahead

Run from the repository root on Linux with 4 KiB pages, a disk-backed
`TMPDIR` that supports eviction, the default scan window and a linker with
`--wrap`. This standalone diagnostic links the ordinary fast library objects.
It is outside the default test glob and does not change the test runner.

```sh
make -j3 test TEST_FILTER=pool/scan_read_ahead TEST_CORES=2 TEST_JOBS=1
make -f test/scan_trace/Makefile scan-trace
make -f test/scan_trace/Makefile check-scan-trace
```

Use `make -f test/scan_trace/Makefile clean-scan-trace` to remove the
standalone binary, object and dependency file. Before changing compilers,
use `make -f test/scan_trace/Makefile clean` to clean the library objects too.

To capture a natural shortfall, run the following once at baseline and again
during existing parallel load. Pick two CPUs allowed by `taskset -pc $$`.
Keep the whole file and exit status, including failures.

```sh
log=$(mktemp)
status=0
RAYFORCE_CORES=2 taskset -c 0,1 build/scan-trace normal >"$log" 2>&1 || status=$?
printf 'trace=%s status=%d\n' "$log" "$status"
grep requested= "$log"
(exit "$status")
```

Normal runs use four workers as in `test_pool.c`. Eight tasks
each walk 1 MiB, touching the first 16 pages of A (mask `ffff`). The gated
walk allows only even 512 KiB chunks. Before the new-pool walk, a separate
pool reads both A and B. Each dispatch uses fresh files. This isolates the
request decision from later residency and witness checks.

Logs are grouped by task. Follow `order` on each worker thread. Offsets and
lengths are column-relative bytes. A one-byte `probe` tests the midpoint behind the worker. A worker can
stay active across tasks, or stop probing after misses. A `range` records the
cache check before advice. Both show the number of actual mincore calls and
the final call's page offset and status (errno zero on success). The trace
never resamples residency.

A positive A probe requires range checks from the next block to the end of
the task's allowed bytes. Later tasks on that worker start at their first
byte. A gap leaves a missing decision even if the remaining requests reach
the floor. A cached range needs no advice. For each
uncached range, the next event in that task must be forwarded `advice`
for the same column, offset and length. The summary counts missing decisions and unmatched
ranges as `missing`, including explicit drops and silent omissions.

Each summary compares forwarded advice with the platform counter delta.
The reported and new-pool floors are 7,864,320 bytes, the gated floor
3,670,016. A shortfall (`SHORT`) exits 1. Missing decisions or advice fail even at or
above the floor (`INVALID`, exit 1). Incomplete logs (including overflow
beyond 64 events per task), unexpected advice, counter mismatches, overcounts
and advice for B or any gated-out bytes also fail. Setup and output errors
exit 2. No case retries or skips.

Run `build/scan-trace MODE` directly to retain a control's failure status.
Only the check script treats the expected failures as successful tests.

| Mode | Intervention |
| --- | --- |
| normal | Observe only |
| evict | Unmap each touched midpoint page from the process with MADV_DONTNEED and evict it from the file cache before the next scan call |
| error | Return -1 with EAGAIN from A midpoint mincore calls |
| cached | Pre-touch the allowed A ranges before dispatch to exercise cached suppression |
| drop | Withhold A advice at the wrapper and record it as dropped |
| drop-one | Record and drop the first gated A request |
| omit-one | Omit that request without recording a drop |
| lost-decision | Replay an offline gated trace with a positive A probe at offset 32,768 and no first range check or advice |
| cache-one | Pre-touch the first allowed gated chunk so its range is cached |

The three `-one` controls and the offline fixture use one worker so the first gated range covers
458,752 bytes after the touched block. The seven remaining 512 KiB
requests meet the floor exactly. Only `cache-one` should pass.

The controls demonstrate possible causes of identical byte totals. They
cannot determine the cause of an earlier untraced failure.
