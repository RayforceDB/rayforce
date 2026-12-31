# GNU make predefines CC=cc, so ?= cannot select clang as the default.
# Keep command-line and environment overrides intact.
ifeq ($(origin CC),default)
CC = clang
endif
# Some targets need clang specifically regardless of $(CC): the fuzzing
# runtime (-fsanitize=fuzzer) and -MJ compilation-database fragments are
# clang-only.  Same precedent as `make coverage`, which pins CC=clang.
CLANG   ?= clang
# The fuzzing runtime (-fsanitize=fuzzer) is implemented in C++, so the
# final link must pull in the C++ standard library.  Using the C++ driver
# for that one link step is the portable way to get its path right; the
# translation units themselves stay C.
CLANGXX ?= clang++
STD     = c17
AR      = ar
TARGET  = rayforce
# Version: the git tag is the single source of truth. Precedence:
#   explicit override (CI passes RAY_VERSION=X.Y.Z from the release PR title)
#   > highest vX.Y.Z git tag > 0.0.0 dev default.
# Release tags sit on master and never flow back into dev, so the highest tag
# is taken from the whole repository rather than from HEAD's ancestry (which
# `git describe` would walk, leaving dev builds on an older release).
# The value is injected into the build via -D below (see DEFS); nothing is
# hand-edited in source to cut a release. See RELEASE.md.
RAY_VERSION ?= $(shell git tag --list 'v[0-9]*.[0-9]*.[0-9]*' --sort=-v:refname 2>/dev/null | head -n 1 | sed 's/^v//')
ifeq ($(strip $(RAY_VERSION)),)
  RAY_VERSION := 0.0.0
endif
VERSION       = $(RAY_VERSION)
VERSION_MAJOR := $(word 1,$(subst ., ,$(RAY_VERSION)))
VERSION_MINOR := $(word 2,$(subst ., ,$(RAY_VERSION)))
VERSION_PATCH := $(word 3,$(subst ., ,$(RAY_VERSION)))
GIT_HASH := $(shell git rev-parse --short HEAD 2>/dev/null || echo "unknown")
BUILD_DATE := $(shell date -u +%Y-%m-%d)
# The objects that embed the build information (commit, version, build date)
# depend on a stamp rewritten only when one of them changes, so an incremental
# build after a new commit, a RAY_VERSION override or a new day rebuilds them
# instead of keeping the previous values (see BUILD_INFO_OBJS below).
BUILD_INFO := $(GIT_HASH) $(RAY_VERSION) $(BUILD_DATE)
BUILD_INFO_STAMP := build/.build-info
$(shell mkdir -p build && { [ "$$(cat $(BUILD_INFO_STAMP) 2>/dev/null)" = "$(BUILD_INFO)" ] || echo "$(BUILD_INFO)" > $(BUILD_INFO_STAMP); })

WARNS_BASE = -Wall -Wextra -Werror -Wstrict-prototypes -Wno-unused-parameter
# On a host whose CPU reports AVX10.1-256, clang -march=native enables
# +avx10.1-256 and, when avx512f is enabled as well, promotes it to
# avx10.1-512.  It reports the promotion as -Winvalid-feature-combination,
# which -Werror turns into a build failure.  AVX10.1-256 alone does not
# establish the failure; it is that combination from -march=native.  The
# diagnostic is demoted back to a visible warning rather than hidden.  This
# only silences the build error: a compile-only check does not validate the
# generated code on such a CPU.  CI alternative: RAY_MARCH=x86-64-v3.
# The option is probed per compiler: clang older than 16 does not know it
# (and -Werror makes the unknown -Wno-error= name fail every object), and
# gcc has no such diagnostic and rejects the name, so both get nothing.
# The fuzz and tsan objects build with $(CLANG), so it is probed separately.
AVX10_DEMOTE := -Wno-error=invalid-feature-combination
avx10_demote = $(shell $(1) -Werror $(AVX10_DEMOTE) -x c -fsyntax-only /dev/null 2>/dev/null && echo $(AVX10_DEMOTE))
WARNS       := $(WARNS_BASE) $(call avx10_demote,$(CC))
WARNS_CLANG := $(WARNS_BASE) $(call avx10_demote,$(CLANG))
DEFS    = -DRAYFORCE_GIT_COMMIT=\"$(GIT_HASH)\" -DRAYFORCE_BUILD_DATE=\"$(BUILD_DATE)\" \
          -DRAY_VERSION_MAJOR=$(VERSION_MAJOR) -DRAY_VERSION_MINOR=$(VERSION_MINOR) \
          -DRAY_VERSION_PATCH=$(VERSION_PATCH) -DRAYFORCE_VERSION=\"$(RAY_VERSION)\"
INCLUDES = -Iinclude -Isrc
# Header-dependency tracking: -MMD emits a .d makefile fragment next to
# each .o listing the headers it included (user headers only, not system);
# -MP adds a phony target per header so deleting a header doesn't break the
# build with a "no rule to make" error.  The fragments are -included below.
DEPFLAGS = -MMD -MP

UNAME_S := $(shell uname -s)

# Target microarchitecture.  Default `native` = build for THIS machine (fastest;
# right for local builds and the per-machine release tarballs).  Override for
# REDISTRIBUTABLE packages (.deb) that must run on any CPU, e.g.
# `make release RAY_MARCH=x86-64-v3` (AVX2 baseline, ~2013+) — a -march=native
# binary handed to a different/older CPU dies with SIGILL.
RAY_MARCH ?= native

DEBUG_CFLAGS   = -fPIC $(WARNS) -std=$(STD) -g -O0 -march=$(RAY_MARCH) -DDEBUG \
  -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -fno-omit-frame-pointer
RELEASE_CFLAGS = -fPIC $(WARNS) -std=$(STD) -O3 -march=$(RAY_MARCH) \
  -funroll-loops -fomit-frame-pointer -fno-math-errno -falign-functions=64 \
  -fassociative-math -ffp-contract=fast -fno-signed-zeros -fno-trapping-math
# -ffunction-sections/-fdata-sections: isolate code/data so static-library
#   clients can discard unused sections with linker GC. Keep this library-only:
#   the server keeps nearly all code live and gains little from these flags.
LIB_CFLAGS = $(RELEASE_CFLAGS) -ffunction-sections -fdata-sections
# -falign-functions=64: start every function on a cache line.  The default
#   16-byte alignment makes hot leaf functions' cost depend on where unrelated
#   edits elsewhere in the same translation unit happen to push them —
#   measured as a reproducible 14% swing on ClickBench q33/q34
#   (exec_group_sp_dyn_emit, ~45% of those queries) from an edit that path
#   never executes.  That noise floor is larger than most real optimisations,
#   so it hides regressions and manufactures phantom ones.  Costs a few KB of
#   padding.
# -fassociative-math: license to reorder FP additions/multiplications.
#   Required for autovectorization of F64 reductions (sum/avg/dot).
#   Without it, scalar_sum_f64_fn at group.c:1666 is a serial latency
#   chain (~3-4 cycles/op) instead of 4-8 lanes/cycle SIMD.
# -ffp-contract=fast: emit FMA (fused multiply-add) where beneficial.
# -fno-signed-zeros: treat -0.0 == +0.0 (matches how distinct/hashset
#   normalises -0.0 → 0.0 in group.c:208).
# -fno-trapping-math: assume FP ops never trap; enables more reorder.
# NOT enabling -ffinite-math-only or -ffast-math: those assume no
#   NaN/Inf, which would break our null sentinels (NaN-encoded nulls
#   in F64 columns).

# Coverage: clang source-based instrumentation.  Sanitizers conflict
# with the profile runtime, so we drop them; -O0 keeps line numbers
# and avoids dead-code regions getting marked uncovered for the
# wrong reason.  See `make coverage` below.
COVERAGE_CFLAGS = -fPIC $(WARNS) -std=$(STD) -g -O0 -march=$(RAY_MARCH) -DDEBUG \
  -fno-omit-frame-pointer -fprofile-instr-generate -fcoverage-mapping
COVERAGE_LDFLAGS = -fprofile-instr-generate -fcoverage-mapping

# Windows: MSYS2 CLANG64/MINGW64 toolchain (x86_64-w64-windows-gnu).  MSYS2's
# own make hides $(OS), so also match `uname -s` (MINGW64_NT-*, CLANG64_NT-*,
# MSYS_NT-*); a native make started from PowerShell/cmd sees OS=Windows_NT.
RAY_WINDOWS := $(if $(filter Windows_NT,$(OS))$(findstring _NT-,$(UNAME_S)),1,)

ifeq ($(RAY_WINDOWS),1)
  # 64-bit off_t / struct stat.st_size: MinGW defaults both to 32 bits, which
  # silently truncates sizes of files over 2 GiB (stat, lseek, ftruncate).
  DEFS           += -D_FILE_OFFSET_BITS=64
  # --stack: 8 MiB like a Linux main thread (the Windows default is 1 MiB,
  # too little for deep DAG/eval recursion).  CreateThread(size 0) inherits
  # it too, so pool workers get the same.  winpthreads (sched_yield,
  # clock_gettime) is linked statically so the binary needs no MSYS2 DLL; the
  # UCRT it also uses ships with Windows 10+.
  LIBS            = -lws2_32 -lmswsock -lkernel32 -ladvapi32 \
                    -Wl,-Bstatic -lpthread -Wl,-Bdynamic \
                    -Wl,--stack,8388608
  RELEASE_LDFLAGS = -Wl,--gc-sections
else ifeq ($(UNAME_S),Linux)
  # -ldl: the RDMA transport loads the verbs library at run time, only on a
  # host that has it (glibc before 2.34 keeps dlopen in its own library).
  LIBS            = -lm -lpthread -ldl
  RELEASE_LDFLAGS = -Wl,--gc-sections -Wl,--as-needed
  SHARED_LIB      = lib$(TARGET).so
  SHARED_LDFLAGS  = -shared -Wl,-soname,$(SHARED_LIB) -Wl,--as-needed
  # Clang sanitizer links: UBSan's overflow check on a 128-bit multiply
  # calls __muloti4, which lives in compiler-rt's builtins archive, but
  # Linux clang links libgcc by default, and libgcc has no __muloti4 on
  # some targets (aarch64).  When $(1) is clang (a wrapper such as
  # `ccache clang` included) and the archive is installed (Debian:
  # libclang-rt-<N>-dev), name it on the link line after everything else,
  # so only the members still missing are taken from it and libgcc stays
  # the runtime library.  gcc, or a clang without the archive, gets nothing.
  san_rt_builtins = $(shell case "`$(1) --version 2>/dev/null`" in (*clang*) \
    f=`$(1) --rtlib=compiler-rt -print-libgcc-file-name 2>/dev/null` && \
    [ -f "$$f" ] && echo " $$f";; esac)
  # Probed once per make run, and only when a sanitizer link expands it.
  SAN_RT_BUILTINS = $(eval SAN_RT_BUILTINS := $$(call san_rt_builtins,$$(CC)))$(SAN_RT_BUILTINS)
  FUZZ_RT_BUILTINS = $(eval FUZZ_RT_BUILTINS := $$(call san_rt_builtins,$$(CLANGXX)))$(FUZZ_RT_BUILTINS)
  # The remote-memory transport (src/core/rdma.c) needs the verbs headers
  # to build; without them it compiles to "never available" and every
  # connection stays on TCP or shared memory.  VERBS_INC points at an
  # include directory holding infiniband/verbs.h when it is not the
  # system's.
  VERBS_INC ?= /usr/include
  ifneq ($(wildcard $(VERBS_INC)/infiniband/verbs.h),)
    DEFS += -DRAY_HAVE_VERBS
    ifneq ($(VERBS_INC),/usr/include)
      DEFS += -isystem $(VERBS_INC)
    endif
  endif
else
  LIBS            = -lm
  RELEASE_LDFLAGS = -Wl,-dead_strip
  SHARED_LIB      = lib$(TARGET).dylib
  SHARED_LDFLAGS  = -dynamiclib -install_name @rpath/$(SHARED_LIB)
endif

DEBUG_LDFLAGS   = -fsanitize=address,undefined$(SAN_RT_BUILTINS)

# Extra build flavours.  Each non-debug flavour gets its OWN object suffix
# because mixing optimized, address-sanitized, thread-sanitized, or hardened
# objects in one link is undefined at best.  The default .o files are the
# debug/test flavour because the harness also spawns ./$(TARGET).
#
# fuzz: coverage-guided fuzzing drivers under fuzz/ link against these
#   objects.  -O1 (not -O0): ~5-10x more executions/sec with still-usable
#   stack traces.  RAY_FUZZING compiles out shell/network escape hatches
#   (see src/lang/syscmd.c) so eval-based fuzzing stays sandboxed.
#   Linux-only: the system toolchain on macOS does not bundle the fuzzer
#   runtime.
FUZZ_CFLAGS = -fPIC $(WARNS_CLANG) -std=$(STD) -g -O1 -march=$(RAY_MARCH) -DDEBUG -DRAY_FUZZING \
  -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer

# tsan: data-race detection for the lock-free pool/heap paths.  Mutually
# exclusive with address sanitizing, hence its own flavour.  DEBUG is kept
# so the invariant checks run under it too.
TSAN_CFLAGS  = -fPIC $(WARNS_CLANG) -std=$(STD) -g -O1 -march=$(RAY_MARCH) -DDEBUG \
  -fsanitize=thread -fno-omit-frame-pointer
TSAN_LDFLAGS = -fsanitize=thread

# hardened: the cloud-deployment tier.  Release optimization levels, but
# keeps symbols and frame pointers (reliable crash backtraces, ~1% cost)
# and RAY_HARDENED promotes the cheap invariant checks that DEBUG-only
# builds would strip.  Same FP-reassociation flags as release — the two
# flavours must not diverge numerically.
HARDENED_CFLAGS = -fPIC $(WARNS) -std=$(STD) -O3 -march=$(RAY_MARCH) -g \
  -fno-omit-frame-pointer -DRAY_HARDENED \
  -funroll-loops -fno-math-errno -fassociative-math -ffp-contract=fast \
  -fno-signed-zeros -fno-trapping-math -falign-functions=64

# ndebug: the debug/test flavour with -DNDEBUG, so every assert() compiles
# away.  Our own builds keep asserts on, but packagers, CMake Release and
# `zig cc` define NDEBUG; code with work inside an assert then silently
# skips it (#652: no builtins were registered).  `make test-ndebug` runs
# the whole suite that way.
NDEBUG_CFLAGS = $(DEBUG_CFLAGS) -DNDEBUG

# fast: the dev-loop test flavour (`make test`).  The DEBUG invariant checks
# and test seams, no sanitizers, -O1.  ASan+UBSan roughly double the suite's
# run time; they run in `make test-full`, which gates every release PR.
FAST_CFLAGS = -fPIC $(WARNS) -std=$(STD) -g -O1 -march=$(RAY_MARCH) -DDEBUG \
  -fno-omit-frame-pointer

# Strict IEEE arithmetic for the ALP / ALP_RD codec (compressed-columns P5):
# its decode is a fixed expression (spec "ALP") and must give the same bits
# in every build profile, so reassociation, contraction and signed-zero
# folding are switched off for these objects only.  Applied LAST on each
# pattern rule's command line, so it overrides the profile's fast-math flags.
STRICT_FP_CFLAGS := -fno-fast-math -fno-unsafe-math-optimizations -fno-associative-math \
  -fno-reciprocal-math -fsigned-zeros -ffp-contract=off
FP_STRICT_src/store/enc_alp := $(STRICT_FP_CFLAGS)
# The scalar aggregate route's floating-point products (src/ops/aggseq.c):
# a product's bits depend on its order, so it multiplies row by row in every
# profile, as the generic per-row path does (#1628).
FP_STRICT_src/ops/aggseq := $(STRICT_FP_CFLAGS)
# The pivoted co-moment sums' exact pivot move (TwoSum), re-expression,
# merge and overflow-safe final correction (src/ops/comom.c): their argument
# holds for the operations in the order written (#1897).
FP_STRICT_src/ops/comom := $(STRICT_FP_CFLAGS)

CFLAGS  = $(DEBUG_CFLAGS)
LDFLAGS = $(DEBUG_LDFLAGS)

# Sources
LIB_SRC  = $(wildcard src/*/*.c)
LIB_SRC := $(filter-out src/app/main.c, $(LIB_SRC))
LIB_OBJ  = $(LIB_SRC:.c=.o)
MAIN_SRC = src/app/main.c
MAIN_OBJ = $(MAIN_SRC:.c=.o)
TEST_SRC = $(wildcard test/*.c)
TEST_OBJ = $(TEST_SRC:.c=.o)

# Per-flavour object lists (see the flavour CFLAGS block above).
REL_LIB_OBJ   = $(LIB_SRC:.c=.rel.o)
LIB_LIB_OBJ   = $(LIB_SRC:.c=.lib.o)
REL_MAIN_OBJ  = $(MAIN_SRC:.c=.rel.o)
FUZZ_LIB_OBJ  = $(LIB_SRC:.c=.fuzz.o)
TSAN_LIB_OBJ  = $(LIB_SRC:.c=.tsan.o)
TSAN_MAIN_OBJ = $(MAIN_SRC:.c=.tsan.o)
TSAN_TEST_OBJ = $(TEST_SRC:.c=.tsan.o)
HARD_LIB_OBJ  = $(LIB_SRC:.c=.hard.o)
HARD_MAIN_OBJ = $(MAIN_SRC:.c=.hard.o)
NDEBUG_LIB_OBJ  = $(LIB_SRC:.c=.ndebug.o)
NDEBUG_MAIN_OBJ = $(MAIN_SRC:.c=.ndebug.o)
NDEBUG_TEST_OBJ = $(TEST_SRC:.c=.ndebug.o)
RELT_LIB_OBJ  = $(LIB_SRC:.c=.reltest.o)
RELT_TEST_OBJ = $(TEST_SRC:.c=.reltest.o)
FAST_LIB_OBJ  = $(LIB_SRC:.c=.fast.o)
FAST_MAIN_OBJ = $(MAIN_SRC:.c=.fast.o)
FAST_TEST_OBJ = $(TEST_SRC:.c=.fast.o)

# Auto-generated header dependencies (one .d per .o, see DEPFLAGS).
# The fragments are -included at the very END of this file — including
# them here would let a .d's first rule (e.g. `foo.o: ...`) become the
# default goal, so bare `make` would build one object instead of `debug`.
DEPS = $(LIB_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d) \
       $(REL_LIB_OBJ:.o=.d) $(REL_MAIN_OBJ:.o=.d) $(LIB_LIB_OBJ:.o=.d) \
       $(FUZZ_LIB_OBJ:.o=.d) \
       $(TSAN_LIB_OBJ:.o=.d) $(TSAN_MAIN_OBJ:.o=.d) $(TSAN_TEST_OBJ:.o=.d) \
       $(HARD_LIB_OBJ:.o=.d) $(HARD_MAIN_OBJ:.o=.d) \
       $(NDEBUG_LIB_OBJ:.o=.d) $(NDEBUG_MAIN_OBJ:.o=.d) $(NDEBUG_TEST_OBJ:.o=.d) \
       $(RELT_LIB_OBJ:.o=.d) $(RELT_TEST_OBJ:.o=.d) \
       $(FAST_LIB_OBJ:.o=.d) $(FAST_MAIN_OBJ:.o=.d) $(FAST_TEST_OBJ:.o=.d)

# Default target (pinned so an -included .d fragment can't steal it).
.DEFAULT_GOAL := default
default: debug

%.o: %.c
	$(CC) -c $(CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.rel.o: %.c
	$(CC) -c $(RELEASE_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.lib.o: %.c
	$(CC) -c $(LIB_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.fuzz.o: %.c
	$(CLANG) -c $(FUZZ_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

# TSan objects build with clang: gcc's -Werror=tsan rejects standalone
# atomic_thread_fence (src/core/platform.h), which clang instruments fine.
%.tsan.o: %.c
	$(CLANG) -c $(TSAN_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.hard.o: %.c
	$(CC) -c $(HARDENED_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.ndebug.o: %.c
	$(CC) -c $(NDEBUG_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

%.fast.o: %.c
	$(CC) -c $(FAST_CFLAGS) $(FP_STRICT_$*) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

# The C suite in the RELEASE FP profile (`make test-release`).  Its own object
# flavour: the release flags plus -DDEBUG, because the suite calls test
# seams compiled only under DEBUG (platform.h, ipc.h, lang/internal.h);
# -DDEBUG changes no FP flag.  The codec object gets the strict group as
# in every flavour; test sources are compiled with strict FP too, so their
# literals (e.g. -0.0) mean what they say.  No sanitizers.
%.reltest.o: %.c
	$(CC) -c $(RELEASE_CFLAGS) -DDEBUG $(FP_STRICT_$*) $(if $(filter test/%,$<),$(STRICT_FP_CFLAGS) -Itest) $(DEPFLAGS) $(DEFS) $(INCLUDES) -o $@ $<

# Sources that embed the build information (ray_git_commit and the version
# accessors, the REPL and crash banners, .sys.build, and the test that compares
# ray_git_commit against GIT_HASH), in every object flavour.
BUILD_INFO_SRCS := src/core/types src/app/repl src/core/crash src/ops/system test/test_types
BUILD_INFO_OBJS := $(foreach v,.o .rel.o .lib.o .fuzz.o .tsan.o .hard.o .ndebug.o .reltest.o .fast.o,$(addsuffix $(v),$(BUILD_INFO_SRCS)))
$(BUILD_INFO_OBJS): $(BUILD_INFO_STAMP)

# Main binary for debug/test (some tests spawn ./$(TARGET) as a server).
$(TARGET): $(LIB_OBJ) $(MAIN_OBJ)
	$(CC) $(CFLAGS) -o $(TARGET) $(LIB_OBJ) $(MAIN_OBJ) $(LIBS) $(LDFLAGS)

# Debug build
debug: CFLAGS = $(DEBUG_CFLAGS)
debug: LDFLAGS = $(DEBUG_LDFLAGS)
debug: $(LIB_OBJ) $(MAIN_OBJ)
	$(CC) $(CFLAGS) -o $(TARGET) $(LIB_OBJ) $(MAIN_OBJ) $(LIBS) $(LDFLAGS)

# Release build
release: $(REL_LIB_OBJ) $(REL_MAIN_OBJ)
	$(CC) $(RELEASE_CFLAGS) -o $(TARGET) $(REL_LIB_OBJ) $(REL_MAIN_OBJ) $(LIBS) $(RELEASE_LDFLAGS)

# Static library
lib: $(LIB_LIB_OBJ)
	rm -f lib$(TARGET).a
	$(AR) rc lib$(TARGET).a $(LIB_LIB_OBJ)

# Shared library: the objects of the static one, linked for a host that loads
# the engine at run time (a binding over a foreign-function interface) and so
# cannot link an archive. Every public symbol is exported, as in the archive.
# It is one build of one commit: like the staged headers below, it promises no
# ABI from one revision to the next. Not built on Windows, where SHARED_LIB is
# unset: the target then says so instead of linking something unnamed.
shared: $(LIB_LIB_OBJ)
	@if [ -z "$(SHARED_LIB)" ]; then echo "make shared: not supported on this platform" >&2; exit 1; fi
	$(CC) $(LIB_CFLAGS) $(SHARED_LDFLAGS) -o $(SHARED_LIB) $(LIB_LIB_OBJ) $(LIBS)

# Install-headers staging root. Mirrors the source layout under include/ so
# the headers' own quoted includes ("ops/ops.h", "store/hnsw.h") resolve
# with -I on this root alone. Kept out of include/ so a staged tree never
# shadows src/ during a build.
#
# STAGE_ROOT is the root actually written. `INSTALL_INCLUDE` names a root
# outright; otherwise the root is install/include, staged under the
# `DESTDIR` directory when that is set. Both may be given:
# INSTALL_INCLUDE wins, because it is the explicit path override. `clean`
# goes through this same definition, so cleaning with the same overrides
# removes what those overrides staged and nothing else.
INSTALL_INCLUDE ?=
STAGE_ROOT = $(if $(INSTALL_INCLUDE),$(INSTALL_INCLUDE),$(if $(DESTDIR),$(DESTDIR)/include,install/include))

# Release tarball: build the optimized binary and the shared library and
# package them as dist/rayforce-<version>-<os>-<arch>.tar.gz plus a SHA-256
# checksum. The library and rayforce.h in one archive are what an embedder
# that loads the engine at run time needs, built from the same commit.
# Used by .github/workflows/release.yml (which passes RAY_VERSION=X.Y.Z) and
# runnable locally. VERSION comes from the tag/override resolved at the top.
dist: release shared
	@mkdir -p dist
	@os=$$(uname -s | tr 'A-Z' 'a-z'); arch=$$(uname -m); \
	 name=$(TARGET)-$(VERSION)-$$os-$$arch; stage=dist/$$name; \
	 mkdir -p $$stage; \
	 cp $(TARGET) $(SHARED_LIB) LICENSE README.md include/rayforce.h $$stage/; \
	 tar -czf dist/$$name.tar.gz -C dist $$name; \
	 rm -rf $$stage; \
	 ( cd dist && { command -v sha256sum >/dev/null 2>&1 && sha256sum $$name.tar.gz || shasum -a 256 $$name.tar.gz; } > $$name.tar.gz.sha256 ); \
	 echo "built dist/$$name.tar.gz"

# Install the headers a C client needs to use the engine in-process: the
# public one plus the internal ones a binding includes directly (issue
# #849). Staged read-only under $(STAGE_ROOT)/rayforce/, laid out as
# the sources are, because the headers include their siblings by
# src-relative path ("ops/ops.h", "store/hnsw.h"). Copies, not symlinks, so
# the staged tree outlives the checkout it came from.
#
# rayforce.h is staged twice: once at the root of $(STAGE_ROOT), which is
# where the internal headers' own `#include <rayforce.h>` looks for it, and
# once nested under rayforce/include/rayforce/.
#
# Two include roots cover the staged tree: -I$(STAGE_ROOT) serves
# <rayforce.h>, -I$(STAGE_ROOT)/rayforce/src serves the internal headers'
# "ops/ops.h" and "store/hnsw.h" forms. <rayforce/rayforce.h> is not
# provided by the staging layout.
#
# Every path in the recipe is quoted, because a staging root may contain
# spaces, and each shell runs under set -e, so a failed step aborts the
# target instead of leaving a partial tree with a success message.
#
# Staging only: no ABI or API promise beyond "these are the headers at this
# commit", and nothing here should be read as one.
INSTALL_HEADERS := include/rayforce.h \
                   src/ops/ops.h src/io/parquet.h src/mem/heap.h \
                   src/store/hnsw.h src/core/platform.h

install-headers:
	@set -e; rm -rf "$(STAGE_ROOT)/rayforce" "$(STAGE_ROOT)/rayforce.h"; \
	d="$(STAGE_ROOT)/rayforce/include/rayforce"; \
	mkdir -p "$$d"; \
	cp include/rayforce.h "$$d/"; \
	chmod 444 "$$d/rayforce.h"
	@set -e; for h in $(filter-out include/rayforce.h,$(INSTALL_HEADERS)); do \
		d="$(STAGE_ROOT)/rayforce/$${h%/*}"; \
		mkdir -p "$$d"; \
		cp "$$h" "$$d/"; \
		chmod 444 "$$d/$${h##*/}"; \
	done
	@set -e; cp include/rayforce.h "$(STAGE_ROOT)/rayforce.h"; \
	chmod 444 "$(STAGE_ROOT)/rayforce.h"
	@echo "staged 7 headers (6 sources, rayforce.h twice) under $(STAGE_ROOT)/rayforce"

# Worker threads per process during tests. Without this the runtime
# auto-sizes to ncpu-1, so on a many-core box the in-process harness AND
# every server it spawns via .sys.exec each create ~ncpu-1 threads — a lot of
# wasted CPU for tiny test inputs. RAYFORCE_CORES (honored by ray_pool_create)
# caps it; children inherit the env. Override for a fuller parallel stress,
# e.g. `make test TEST_CORES=0` (serial) or `make test TEST_CORES=8`.
TEST_CORES ?= 2
TEST_FILTER ?=
TEST_ARGS = $(if $(TEST_FILTER),-f $(TEST_FILTER),)
# Test processes: the driver forks TEST_JOBS workers and hands each one test
# at a time, slowest first (from <binary>.times, written by the last run).
# TEST_JOBS=1 runs everything in one process, in file order.
TEST_JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
# fsync, directory fsync and msync(MS_SYNC) are no-ops under the suite
# (RAYFORCE_NO_FSYNC): a test cannot observe durability, and on a busy or
# nearly full disk each flush costs milliseconds -- about a third of the
# suite's wall time.  TEST_FSYNC=1 keeps the real flushes.
TEST_ENV = RAYFORCE_CORES=$(TEST_CORES) $(if $(TEST_FSYNC),,RAYFORCE_NO_FSYNC=1)
TEST_RUN = $(TEST_ENV) ./$(1) -j $(TEST_JOBS) $(TEST_ARGS)

# The dev-loop suite: FAST_CFLAGS (DEBUG checks, no sanitizers), --quick (no
# equivalence pass, no randomized stress soak), every test in parallel.
# Relinks ./$(TARGET) in the same flavour: test/rfl/system/ipc_diff.rfl
# spawns it as an IPC server via .sys.exec.
test: $(FAST_LIB_OBJ) $(FAST_MAIN_OBJ) $(FAST_TEST_OBJ)
	$(CC) $(FAST_CFLAGS) -o $(TARGET) $(FAST_LIB_OBJ) $(FAST_MAIN_OBJ) $(LIBS)
	$(CC) $(FAST_CFLAGS) -o $(TARGET).test.fast $(FAST_LIB_OBJ) $(FAST_TEST_OBJ) $(LIBS) -Itest
# Temporary macOS CI measurement. Leave TEST_RUN overrides (notably :)
# alone. Only the quick suite gates CI; the two isolated probes are for
# comparison with each other, not with the parallel suite's load.
ifeq ($(UNAME_S)-$(CI)-$(origin TEST_RUN),Darwin-true-file)
	@report=$$(mktemp "$${TMPDIR:-/tmp}/ray-wait.XXXXXXXX") || exit 1; \
	trap 'rm -f "$$report"' EXIT; \
	export RAY_POOL_WAIT_DIAG="$$report"; \
	status=0; $(call TEST_RUN,$(TARGET).test.fast) --quick || status=$$?; \
	echo 'pool/wait_diag: quick suite'; cat "$$report"; \
	for mode in default 0; do \
		echo "pool/wait_diag: isolated PTHREAD_YIELD_TO_ZERO=$$mode"; \
		: > "$$report"; \
		( unset PTHREAD_YIELD_TO_ZERO; \
		  if [ "$$mode" = 0 ]; then export PTHREAD_YIELD_TO_ZERO=0; fi; \
		  $(TEST_ENV) ./$(TARGET).test.fast -j 1 -f pool/wait_diag --quick \
		) || echo "isolated probe exited $$?"; \
		cat "$$report"; \
	done; \
	exit "$$status"
else
	$(call TEST_RUN,$(TARGET).test.fast) --quick
endif

# The whole suite under ASan+UBSan: every test, the equivalence pass and the
# stress soak.  The gate for release PRs (dev -> master); also what coverage
# and the nightly jobs build on.
test-full: test-full-bin
	$(call TEST_RUN,$(TARGET).test)

test-full-bin: CFLAGS = $(DEBUG_CFLAGS)
test-full-bin: LDFLAGS = $(DEBUG_LDFLAGS)
test-full-bin: $(LIB_OBJ) $(MAIN_OBJ) $(TEST_OBJ)
	$(CC) $(CFLAGS) -o $(TARGET) $(LIB_OBJ) $(MAIN_OBJ) $(LIBS) $(LDFLAGS)
	$(CC) $(CFLAGS) -o $(TARGET).test $(LIB_OBJ) $(TEST_OBJ) $(LIBS) $(LDFLAGS) -Itest

# The suite with every assert() compiled out (see NDEBUG_CFLAGS).  Relinks
# ./$(TARGET) in the same flavour, as `test` does, for the IPC-diff tests.
test-ndebug: $(NDEBUG_LIB_OBJ) $(NDEBUG_MAIN_OBJ) $(NDEBUG_TEST_OBJ)
	$(CC) $(NDEBUG_CFLAGS) -o $(TARGET) $(NDEBUG_LIB_OBJ) $(NDEBUG_MAIN_OBJ) $(LIBS) $(DEBUG_LDFLAGS)
	$(CC) $(NDEBUG_CFLAGS) -o $(TARGET).test $(NDEBUG_LIB_OBJ) $(NDEBUG_TEST_OBJ) $(LIBS) $(DEBUG_LDFLAGS) -Itest
	$(call TEST_RUN,$(TARGET).test)

# The suite over the .reltest.o flavour (see its pattern rule).  Does not
# relink ./$(TARGET): tests that spawn it get whatever build is on disk.
test-release: $(RELT_LIB_OBJ) $(RELT_TEST_OBJ)
	$(CC) $(RELEASE_CFLAGS) -o $(TARGET).test.rel $(RELT_LIB_OBJ) $(RELT_TEST_OBJ) $(LIBS) $(RELEASE_LDFLAGS)
	$(call TEST_RUN,$(TARGET).test.rel)

# Multi-GiB generation-2 STR pool limits (spec "Large data").  Needs ~10 GiB
# of RAM and ~5 GiB of free space under /tmp.
test-large: CFLAGS = $(DEBUG_CFLAGS)
test-large: LDFLAGS = $(DEBUG_LDFLAGS)
test-large: $(LIB_OBJ) $(MAIN_OBJ) $(TEST_OBJ)
	$(CC) $(CFLAGS) -o $(TARGET).test $(LIB_OBJ) $(TEST_OBJ) $(LIBS) $(LDFLAGS) -Itest
	$(TEST_ENV) ./$(TARGET).test -f large/

# Generation-2 wire structs compile to the same layout on wasm32 (no libc
# needed: test/wasm/stub supplies the three string.h declarations).
check-wasm32-layout:
	clang --target=wasm32 -ffreestanding -fsyntax-only -std=c17 -Wall -Werror \
	    -Itest/wasm/stub -Isrc -Iinclude test/wasm/layout_check.c

# ─── ThreadSanitizer ────────────────────────────────────────────────
# Data-race detection for the lock-free pool/heap paths, which the
# default ASan build cannot see (ASan and TSan are mutually exclusive,
# hence the separate .tsan.o object flavour).  TSAN_CORES defaults to 4:
# the harness default of 2 under-exercises the SPMC work-stealing ring,
# and TSan wants real contention to observe races.
#
# tsan-test runs the IN-PROCESS concurrency suites by default (pool /
# heap / parallel / stress); the IPC-diff tests spawn ./$(TARGET) as a
# server and would mix build flavours, so they are out of scope here.
# Narrow or widen with TSAN_FILTER, e.g. `make tsan-test TSAN_FILTER=pool`.
TSAN_CORES  ?= 4
TSAN_FILTER ?= stress
TSAN_ENV     = TSAN_OPTIONS="suppressions=$(PWD)/.tsan-suppressions history_size=7 second_deadlock_stack=1 halt_on_error=0"

tsan: $(TSAN_LIB_OBJ) $(TSAN_MAIN_OBJ)
	$(CLANG) $(TSAN_CFLAGS) -o $(TARGET).tsan $(TSAN_LIB_OBJ) $(TSAN_MAIN_OBJ) $(LIBS) $(TSAN_LDFLAGS)

tsan-test: $(TSAN_LIB_OBJ) $(TSAN_TEST_OBJ)
	$(CLANG) $(TSAN_CFLAGS) -o $(TARGET).test.tsan $(TSAN_LIB_OBJ) $(TSAN_TEST_OBJ) $(LIBS) $(TSAN_LDFLAGS) -Itest
	RAYFORCE_CORES=$(TSAN_CORES) $(TSAN_ENV) ./$(TARGET).test.tsan $(if $(TSAN_FILTER),-f $(TSAN_FILTER),)

# ─── Hardened cloud tier ────────────────────────────────────────────
# The build flavour shipped to the cloud: release optimisation and the
# same FP-reassociation flags as `release` (so the two never diverge
# numerically), but keeps debug symbols and frame pointers for reliable
# crash backtraces (~1% cost) and defines RAY_HARDENED, which promotes
# the cheap invariant checks that a plain release strips.  The fatal-
# signal handler (src/core/crash.c) is compiled into every flavour and
# installed unconditionally from main().
# -rdynamic exports the dynamic symbol table so backtrace_symbols_fd in the
# crash handler resolves function NAMES (not just module+offset) in a
# production trace.  Worth the slightly larger symbol table for a cloud
# binary whose crashes must be diagnosable from logs alone.
hardened: $(HARD_LIB_OBJ) $(HARD_MAIN_OBJ)
	$(CC) $(HARDENED_CFLAGS) -o $(TARGET) $(HARD_LIB_OBJ) $(HARD_MAIN_OBJ) $(LIBS) $(RELEASE_LDFLAGS) -rdynamic

# Coverage report.  Builds both binaries with clang source-based
# instrumentation, runs the test suite (writing one .profraw per
# process — the test binary AND every IPC server it spawns —
# thanks to LLVM_PROFILE_FILE='%p' giving each pid a unique file),
# merges, and emits an HTML report under coverage_html/.
#
# Requires clang + llvm-profdata + llvm-cov.  Sanitizers are dropped
# for this build (incompatible with the profile runtime).
coverage:
	@command -v clang         >/dev/null || { echo "coverage: clang not found";         exit 1; }
	@command -v llvm-profdata >/dev/null || { echo "coverage: llvm-profdata not found"; exit 1; }
	@command -v llvm-cov      >/dev/null || { echo "coverage: llvm-cov not found";      exit 1; }
	$(MAKE) clean
	rm -f cov-*.profraw default.profraw coverage.profdata
	rm -rf coverage_html
	LLVM_PROFILE_FILE='cov-%p.profraw' $(MAKE) test-full \
		CC=clang \
		DEBUG_CFLAGS='$(COVERAGE_CFLAGS)' \
		DEBUG_LDFLAGS='$(COVERAGE_LDFLAGS)'
	llvm-profdata merge -sparse cov-*.profraw -o coverage.profdata
	llvm-cov show ./$(TARGET).test \
		-instr-profile=coverage.profdata \
		-format=html -output-dir=coverage_html \
		-show-line-counts-or-regions \
		-ignore-filename-regex='test/.*|/usr/.*|.*_alloc_stub\.c|include/rayforce\.h'
	@echo
	@echo "=== coverage summary ==="
	@llvm-cov report ./$(TARGET).test \
		-instr-profile=coverage.profdata \
		-ignore-filename-regex='test/.*|/usr/.*|.*_alloc_stub\.c|include/rayforce\.h' 2>/dev/null | tail -3
	@echo
	@echo "→ coverage_html/index.html"

# Compilation database for editors and standalone analyzers.  Flags are
# uniform across every translation unit, so no build-interception tool is
# needed: a syntax-only pass with -MJ emits one JSON fragment per file and
# the fragments concatenate into compile_commands.json.
compdb:
	@rm -rf build_compdb && mkdir -p build_compdb
	@i=0; for f in $(LIB_SRC) $(MAIN_SRC); do \
	  i=$$((i+1)); \
	  $(CLANG) -c -o /dev/null -std=$(STD) -DDEBUG $(DEFS) $(INCLUDES) \
	    -MJ build_compdb/$$i.json $$f || exit 1; \
	done
	@{ echo '['; cat build_compdb/*.json | sed '$$s/,$$//'; echo ']'; } > compile_commands.json
	@rm -rf build_compdb
	@echo "compile_commands.json: $$(grep -c '"file"' compile_commands.json) entries"

# ─── Fuzzing (coverage-guided; clang + Linux only) ──────────────────
# Drivers live under fuzz/ and link against the address-sanitized
# .fuzz.o library objects.  Grown corpora live in fuzz/corpus/<t>/
# (gitignored); committed starter inputs live in fuzz/seeds/<t>/.
#
#   make fuzz-parse                 # 60s (default) run of one target
#   make fuzz-parse FUZZ_RUNTIME=0  # run until a crash / Ctrl-C
#   make fuzz-smoke                 # short CI pass over the fast targets
#
# The system toolchain on macOS does not ship the fuzzer runtime, so
# these targets are Linux-only by design; CI gates them to ubuntu.
FUZZ_RUNTIME ?= 60
FUZZ_CORPUS_ROOT ?= fuzz/corpus
FUZZ_OPTS     = -rss_limit_mb=4096 -timeout=10 -max_len=65536 -print_final_stats=1
FUZZ_TARGETS  = parse numparse de eval csv journal parquet select_merge read_value tz
# Escape hatch for hosts where clang auto-selects a gcc toolchain dir that
# lacks libstdc++ (e.g. a partially-installed newer gcc shadowing the real
# one).  Normally empty; set on such a box, e.g.
#   make fuzz-smoke FUZZ_LDEXTRA=--gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/11
FUZZ_LDEXTRA ?=

# Per-target dictionary (defaults to the rayfall token dict; override in
# the map below).  numparse needs no dictionary.
DICT_parse    = rayfall
DICT_eval     = rayfall
DICT_de       = frame
DICT_journal  = frame
DICT_csv      = csv
DICT_read_value = rayfall

# The driver .c is compiled with fuzzer instrumentation; the link goes
# through the C++ driver so the fuzzer runtime's C++ dependency resolves.
build_fuzz/fuzz_%: fuzz/fuzz_%.c $(FUZZ_LIB_OBJ)
	@mkdir -p build_fuzz
	$(CLANG) -c $(FUZZ_CFLAGS) -fsanitize=fuzzer $(DEFS) $(INCLUDES) -Ifuzz \
	  -o build_fuzz/$*.o $<
	$(CLANGXX) -fsanitize=fuzzer,address,undefined $(FUZZ_LDEXTRA) \
	  -o $@ build_fuzz/$*.o $(FUZZ_LIB_OBJ) $(LIBS)$(FUZZ_RT_BUILTINS)

# Reuse instrumented objects across fuzz targets and linker retries.
.SECONDARY: $(FUZZ_LIB_OBJ)
.PRECIOUS: build_fuzz/fuzz_%

fuzz-%: build_fuzz/fuzz_%
	@mkdir -p "$(FUZZ_CORPUS_ROOT)/$*"
	@dict=$(DICT_$*); \
	 dictopt=$${dict:+-dict=fuzz/dict/$$dict.dict}; \
	 seeds=$$( [ -d fuzz/seeds/$* ] && echo fuzz/seeds/$* ); \
	 set -x; \
	 ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
	 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
	   ./build_fuzz/fuzz_$* "$(FUZZ_CORPUS_ROOT)/$*" $$seeds \
	   $$dictopt $(FUZZ_OPTS) -max_total_time=$(FUZZ_RUNTIME)

# Short smoke pass for PR CI — a healthy corpus finds nothing new in a
# minute, and any crash it surfaces is a genuine regression.
fuzz-smoke:
	$(MAKE) fuzz-parse fuzz-numparse fuzz-de FUZZ_RUNTIME=60

.PHONY: fuzz-smoke

# Instruction-count bounds for the keyless aggregates of a plain column
# (#1628): each runs a typed loop per column type.  Counts with callgrind
# (exact, no hardware counters), so it needs valgrind; built for AVX2, which
# valgrind executes (it has no AVX-512).  The nightly workflow runs it with
# gcc 12, the compiler CI builds with.
bench-keyless-agg:
	$(MAKE) clean
	$(MAKE) release RAY_MARCH=x86-64-v3
	sh bench/keyless_agg/check.sh ./rayforce
.PHONY: bench-keyless-agg

# ─── Static analysis ────────────────────────────────────────────────
# clang-tidy runs OUTSIDE the build: it never touches the real compiler
# warnings or -Werror.  Flags are uniform across every translation unit,
# so we pass them after `--` and skip the compilation database entirely
# (the `.clang-tidy` file selects the correctness-only check set).
# `make tidy FILES="src/ops/foo.c"` narrows to specific files.
TIDY_FLAGS = -std=$(STD) -DDEBUG $(DEFS) $(INCLUDES)
FILES     ?= $(LIB_SRC) $(MAIN_SRC)

tidy:
	@command -v clang-tidy >/dev/null || { echo "tidy: clang-tidy not found"; exit 1; }
	clang-tidy --quiet $(FILES) -- $(TIDY_FLAGS)

# cppcheck is a second-opinion linter — advisory only, never a gate.
#
# CPPCHECK_DEFS pins ONE preprocessor configuration: the gcc / x86-64 / Linux
# debug build CI compiles.  Given no -D, cppcheck enumerates the #ifdef
# combinations it finds (platform, DEBUG, endianness, fuzzing) and analyses
# each file up to 12 times — most files hit that cap, which is what made
# the whole-tree pass take ~50 minutes.  Undefined macros stay undefined, so
# the Windows/macOS/WASM branches are not analysed here; every Linux file is.
# __has_attribute is given as 0: the analyser cannot evaluate the builtin in
# an #if (parse.c), and the attributes it guards change no code paths.
# System headers are not read (missingIncludeSystem), so a macro they define
# that the code tests in an #if is given here with its Linux value:
# MADV_DONTFORK (<sys/mman.h>), whose absence on Linux is an #error in
# mem/heap.c (a spill mapping must not be inherited by fork(), #1138).
CPPCHECK_DEFS = -D__linux__ -D__GNUC__ -D__x86_64__ -D__SIZEOF_INT128__=16 \
  -D__ORDER_LITTLE_ENDIAN__=1234 -D__BYTE_ORDER__=1234 -D__GLIBC__ -DDEBUG \
  '-D__has_attribute(x)=0' -DMADV_DONTFORK=10

cppcheck:
	@command -v cppcheck >/dev/null || { echo "cppcheck: not found"; exit 1; }
	cppcheck --enable=warning,portability --inline-suppr --error-exitcode=1 \
	  -j $(shell nproc 2>/dev/null || echo 4) \
	  --suppress=missingIncludeSystem \
	  --suppress=assignBoolToPointer \
	  --suppress=nullPointerRedundantCheck \
	  --suppress=normalCheckLevelMaxBranches \
	  --std=c17 -q $(CPPCHECK_DEFS) $(INCLUDES) src/
# assignBoolToPointer: cppcheck misparses the GNU computed-goto label
#   address `&&label` (a void*) as a logical-AND yielding a bool.
# nullPointerRedundantCheck: a heuristic that fires on the codebase's
#   deliberate defensive "check then use" ordering; reviewed as benign.
# normalCheckLevelMaxBranches: an information notice (cppcheck >= 2.11) that
#   the default check level limits branch analysis; not a finding.

.PHONY: tidy cppcheck

# The built-in time zone database, regenerated once a release from the newest
# IANA archive, with tzcode's zic of the same release (see RELEASE.md):
#   make tzdata TZDATA=tzdata2026f.tar.gz ZIC=tz2026f/zic
tzdata:
	@test -n "$(TZDATA)" || { echo "usage: make tzdata TZDATA=path/to/tzdataYYYYx.tar.gz ZIC=path/to/tzcodeYYYYx/zic"; exit 2; }
	python3 scripts/gen-tzdata.py $(TZDATA) --zic "$(or $(ZIC),zic)" -o src/core/tzdata.c

# Every registered builtin is listed in the reference with its summary, and
# the generated parts of the reference pages match src/lang/sig.c.
docs-check:
	python3 scripts/check-builtin-docs.py
.PHONY: docs-check

# Write the generated parts of the reference pages from src/lang/sig.c.
docs-gen:
	python3 scripts/check-builtin-docs.py --write
.PHONY: docs-gen

clean:
	-rm -f $(LIB_OBJ) $(MAIN_OBJ) $(TEST_OBJ) $(REL_LIB_OBJ) $(REL_MAIN_OBJ) $(LIB_LIB_OBJ)
	-rm -f lib$(TARGET).so lib$(TARGET).dylib
	-rm -f $(FUZZ_LIB_OBJ) $(TSAN_LIB_OBJ) $(TSAN_MAIN_OBJ) $(TSAN_TEST_OBJ) \
	       $(HARD_LIB_OBJ) $(HARD_MAIN_OBJ) \
	       $(NDEBUG_LIB_OBJ) $(NDEBUG_MAIN_OBJ) $(NDEBUG_TEST_OBJ) \
	       $(RELT_LIB_OBJ) $(RELT_TEST_OBJ) \
	       $(FAST_LIB_OBJ) $(FAST_MAIN_OBJ) $(FAST_TEST_OBJ)
	-rm -f $(DEPS)
	-rm -f $(TARGET) $(TARGET).test $(TARGET).test.rel $(TARGET).test.fast lib$(TARGET).a
	-rm -f $(TARGET).test*.times
	-rm -f $(TARGET).tsan $(TARGET).test.tsan
	-rm -rf build build_release build_fuzz build_compdb dist
	-rm -rf "$(STAGE_ROOT)/rayforce"
	-rm -f "$(STAGE_ROOT)/rayforce.h"
	# Test-generated fixtures (see test/rfl/system/*.rfl) — should not linger after a run.
	-rm -f rf_test_*.csv
	# Coverage artefacts (see `make coverage`).
	-rm -f cov-*.profraw default.profraw coverage.profdata
	-rm -rf coverage_html

.PHONY: check-wasm32-layout default debug release lib shared dist install-headers test test-full test-full-bin test-ndebug test-release test-large coverage compdb tsan tsan-test hardened fuzz-smoke bench-keyless-agg tidy cppcheck tzdata clean

# Header dependencies last: .d fragments only add prerequisites to the
# object targets above, and being last they can't hijack the default goal.
# -include silently skips any that don't exist yet (first build).
-include $(DEPS)
