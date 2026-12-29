# Linux, from the repository root: make -f test/guard_trace/Makefile check-guard-trace
include Makefile

.PHONY: check-guard-trace
check-guard-trace: $(FAST_LIB_OBJ) $(FAST_MAIN_OBJ)
	@set -eu; d=$$(mktemp -d); trap 'rm -rf "$$d"' EXIT; \
	$(CC) $(FAST_CFLAGS) $(INCLUDES) -o "$$d/trace" test/guard_trace/trace.c $^ $(LIBS) -Wl,--wrap=ray_gt_fn,--wrap=ray_add_fn; \
	"$$d/trace" -c 1 test/guard_trace/guard.rfl >"$$d/out"; \
	printf '8\n8\n8\n8\nproducer\n8\nproducer\n8\nproducer\n8\nproducer\n8\nproducer\n8\n8\n8\ncomparison\ntrue\nproducer\n[[10] [40] [1] [11]]\nproducer\n[[10] [42] [1] [11]]\nproducer\n[[10] [42] [1] [11]]\nproducer\n[[10] [42] [1] [11]]\n' | diff -u - "$$d/out"
