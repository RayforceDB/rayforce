#!/bin/sh
# Run from the repository root. Count stored ids examined by the private
# lookup without adding counters to the hot path or relying on wall time.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

{
    echo 'static long long probes;'
    sed '/^static int64_t layer_local_idx(/,/^}/ {
        s/layer->node_ids\[/(probes++, layer->node_ids)[/g
    }' src/store/hnsw.c
    cat <<'C'

/* Exercise the real builder in isolation, including zero-filled allocations. */
void* ray_sys_alloc(size_t size) { return calloc(1, size); }
void ray_sys_free(void* ptr) { free(ptr); }
bool ray_interrupted(void) { return false; }
ray_err_t ray_mkdir(const char* path) { (void)path; return RAY_ERR_IO; }

static int check_layer(const ray_hnsw_layer_t* layer, int dense) {
    long long max = 0;
    for (int64_t i = 0; i < layer->n_nodes; i++) {
        probes = 0;
        if (layer_local_idx(layer, layer->node_ids[i]) != i || probes == 0) return 1;
        if (probes > max) max = probes;
    }
    int bound = dense ? 1 : (int)log2((double)layer->n_nodes) + 2;
    printf("rows=%lld max=%lld bound=%d\n", (long long)layer->n_nodes, max, bound);
    return max > bound;
}

int main(void) {
    int64_t ids[4096];
    ray_hnsw_layer_t layer = { .node_ids = ids };
    int failed = 0;
    for (int n = 512; n <= 4096; n *= 2) {
        layer.n_nodes = n;
        for (int stride = 1; stride <= 2; stride++) {
            for (int i = 0; i < n; i++) ids[i] = stride * i;
            failed |= check_layer(&layer, stride == 1);
        }
    }
    /* At fixed M and ef, allow for the beam filling on small graphs.
     * A binary search for every upper-layer visit exceeds this margin. */
    static float vectors[8192 * 4];
    uint32_t seed = 1;
    for (int i = 0; i < 8192 * 4; i++) {
        seed = seed * 1664525u + 1013904223u;
        vectors[i] = (float)(seed >> 8);
    }
    double initial = 0;
    for (int n = 512; n <= 8192; n *= 4) {
        hnsw_rng_state = 42;
        probes = 0;
        ray_hnsw_t* idx = ray_hnsw_build(vectors, n, 4, RAY_HNSW_L2, 16, 100);
        if (!idx) return 1;
        double per_insert = (double)probes / (n - 1);
        printf("n=%d build probes=%lld per insert=%.2f\n", n, probes, per_insert);
        if (n == 512) initial = per_insert;
        if (probes < n - 1 || per_insert > 1.15 * initial) failed = 1;
        for (int32_t l = 0; l < idx->n_layers; l++)
            failed |= check_layer(&idx->layers[l], l == 0);
        ray_hnsw_free(idx);
    }
    return failed;
}
C
} > "$tmp/probe.c"

"${CC:-cc}" -std=c17 -DDEBUG -O2 -Wall -Wextra -Werror -Iinclude -Isrc -Isrc/store "$tmp/probe.c" -lm -o "$tmp/probe"
"$tmp/probe"
