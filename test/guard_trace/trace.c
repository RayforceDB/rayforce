/* Trace only the diagnostic CLI. The comparison following the caught error
 * proves the linker hook sees ordinary calls through the builtin table. */
#include <rayforce.h>
#include <stdio.h>

extern ray_t* __real_ray_gt_fn(ray_t*, ray_t*);
ray_t* __wrap_ray_gt_fn(ray_t* a, ray_t* b) {
    puts("comparison");
    fflush(stdout);
    return __real_ray_gt_fn(a, b);
}

/* The producer must run once, even though its consumer reads w twice. */
extern ray_t* __real_ray_add_fn(ray_t*, ray_t*);
ray_t* __wrap_ray_add_fn(ray_t* a, ray_t* b) {
    if (a->type == -RAY_I64 && b->type == -RAY_I64 && a->i64 == 10 && b->i64 == 11) {
        puts("producer");
        fflush(stdout);
    }
    return __real_ray_add_fn(a, b);
}
