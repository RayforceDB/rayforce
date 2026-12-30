# From the repository root, make -f test/scan_trace/Makefile scan-trace
include Makefile

trace_obj := test/scan_trace/trace.fast.o
-include $(trace_obj:.o=.d)

.PHONY: scan-trace check-scan-trace clean-scan-trace
scan-trace: build/scan-trace

build/scan-trace: $(trace_obj) $(FAST_LIB_OBJ)
	$(CC) $(FAST_CFLAGS) -o $@ $^ $(LIBS) -Wl,--wrap=mincore \
	    -Wl,--wrap=ray_vm_resident -Wl,--wrap=ray_vm_advise_willneed

check-scan-trace: scan-trace
	sh test/scan_trace/check.sh

clean: clean-scan-trace
clean-scan-trace:
	rm -f build/scan-trace $(trace_obj) $(trace_obj:.o=.d)
