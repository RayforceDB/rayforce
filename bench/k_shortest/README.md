# k-shortest: build, load, first and repeated queries

Times `ray_k_shortest` on one generated graph per process. The first query on
an attached weight column checks every weight; later ones on the same graph do
not (`ray_csr_weights_ok` in `src/store/csr.h`), so the two are reported
apart. It is run by hand: nothing in CI builds it, and it has no thresholds.

```sh
make CC=gcc lib
gcc -std=c17 -O3 -march=native -DNDEBUG -Iinclude -Isrc \
  bench/k_shortest/main.c librayforce.a -rdynamic -lm -lpthread -ldl -o /tmp/k-shortest
mkdir -p /tmp/k-shortest-rel
taskset -c 0 /tmp/k-shortest shuffled 1000000 /tmp/k-shortest-rel
```

Usage: `k-shortest KIND EDGES [DIR]`. With `DIR`, an existing directory, the
graph is also saved there, then loaded and mapped. Output is tab-separated:
kind, edges, measurement, ms of thread CPU time, and `ok` or the error code.

| Kind | Graph |
|---|---|
| `shuffled` | 100,000 nodes, uniform random endpoints, weights 1 to 1000 (xorshift64, seed 88172645463325252). The first edge weighs 0. |
| `ordered` | the same edges, sorted by source |
| `shuffled-dropped`, `ordered-dropped` | plus a last row the build drops, of weight -1: the queries succeed |
| `shuffled-retained`, `ordered-retained` | plus a last edge of weight -1 that no search reaches: `domain` |
| `hub` | 4 nodes, all but 3 of the edges parallel |
| `chain` | one path of EDGES hops; use 10000 |

- `adjacent` asks for the ends of the zero-weight edge, so the search stops
  after one hop. `distant` asks for node 0 to node 99999.
- `first` is the first query after `ray_rel_set_props`; `repeat` is the median
  of those that follow it.
- `distant k3` runs up to 1,000,000 edges. 16,000,000 edges need about 1.5 GB.

To compare revisions, build `librayforce.a` of each with the same compiler,
compile this file against each tree, and alternate fresh processes for several
rounds. The harness uses only `src/ops/ops.h` declarations, so it also builds
against revisions without the remembered check.
