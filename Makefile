-include config.mk

CC        := gcc
RV32_CC   ?= riscv32-unknown-linux-gnu-gcc

SRC_DIR  := src
INC_DIR  := include
WAMR_DIR := wasm-micro-runtime
SCRIPTS  := scripts

BUILD_DIR         := build
RV32_BUILD_DIR    := $(BUILD_DIR)/rv32
WAMR_BUILD_DIR    := $(RV32_BUILD_DIR)/wamr
IWASM_BUILD_DIR   := $(BUILD_DIR)/iwasm-rv32
TEST_BUILD_DIR    := $(BUILD_DIR)/tests
BENCH_BUILD_DIR   := $(BUILD_DIR)/bench
ASAN_BUILD_DIR    := $(BUILD_DIR)/asan
COV_BUILD_DIR     := $(BUILD_DIR)/cov
ANALYZE_BUILD_DIR := $(BUILD_DIR)/analyze

# the RV32_CC the riscv32 builds were made with, rewritten when it changes
RV32_CC_STAMP := $(RV32_BUILD_DIR)/rv32_cc

WARNINGS := \
	-Wall \
	-Wextra \
	-Wshadow \
	-Wconversion \
	-Wcast-qual \
	-Wstrict-prototypes \
	-Wmissing-prototypes \
	-Wformat=2 \
	-Wnull-dereference \
	-Wduplicated-cond \
	-Wlogical-op \
	-Wdouble-promotion \
	-Wundef \
	-Wwrite-strings \
	-Wredundant-decls \
	-Wmissing-declarations \
	-Wnested-externs \
	-Wold-style-definition

CFLAGS        := -std=gnu17 $(WARNINGS) -g -O1 -MMD -MP
HOST_FLAGS    := -DIR_ENABLE_DUMP
ASAN_FLAGS    := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
COV_FLAGS     := --coverage -O0
ANALYZE_FLAGS := -fanalyzer -Werror

SRCS        := $(wildcard $(SRC_DIR)/*.c)
INCS        := $(wildcard $(SRC_DIR)/*.h) $(wildcard $(INC_DIR)/wasmc/*.h)
FORMAT_SRCS := $(SRCS) $(INCS) main.c readaot.c run_tests.c
TIDY_SRCS   := $(SRCS) main.c readaot.c

# The public headers are in $(INC_DIR)/wasmc/, the private ones in $(SRC_DIR)/
LIB_INCLUDES := -I$(INC_DIR) -I$(SRC_DIR)
APP_INCLUDES := -I$(INC_DIR)

RV32_OBJS := $(patsubst $(SRC_DIR)/%.c, $(RV32_BUILD_DIR)/%.o, $(SRCS))

# ---- Targets -----

all: $(BUILD_DIR)/wasmc $(BUILD_DIR)/readaot

iwasm: $(IWASM_BUILD_DIR)/iwasm

test: $(RV32_BUILD_DIR)/run_tests
	@$(SCRIPTS)/test-spec.sh $< $(TEST_BUILD_DIR)

test-bench: $(BUILD_DIR)/wasmc $(IWASM_BUILD_DIR)/iwasm
	@$(SCRIPTS)/test-bench.sh $(BUILD_DIR)/wasmc $(IWASM_BUILD_DIR)/iwasm $(BENCH_BUILD_DIR)

test-asan: $(ASAN_BUILD_DIR)/wasmc
	@$(SCRIPTS)/test-asan.sh $(ASAN_BUILD_DIR)

coverage: $(COV_BUILD_DIR)/wasmc
	@$(SCRIPTS)/coverage.sh $(COV_BUILD_DIR) $(SRC_DIR)

rv32-cc-check:
	@$(SCRIPTS)/rv32-cc-check.sh '$(RV32_CC)'

format:
	clang-format -i $(FORMAT_SRCS)

format-check:
	clang-format --dry-run --Werror $(FORMAT_SRCS)

infer:
	$(MAKE) clean
	infer run --progress-bar-style plain -- $(MAKE) all

tidy:
	clang-tidy $(TIDY_SRCS) -- $(CFLAGS) $(HOST_FLAGS) $(LIB_INCLUDES)

cppcheck:
	$(SCRIPTS)/cppcheck.sh $(BUILD_DIR)/cppcheck $(LIB_INCLUDES) $(TIDY_SRCS)

# GCC's static analyzer runs while compiling, so analyze compiles each
# host source into $(ANALYZE_BUILD_DIR); only changed files are reanalyzed.
analyze: $(patsubst %.c, $(ANALYZE_BUILD_DIR)/%.o, $(notdir $(TIDY_SRCS)))

clean:
	rm -rf $(BUILD_DIR)

help:
	@echo "Targets:"
	@echo "  all (default)  build the host tools: $(BUILD_DIR)/wasmc and $(BUILD_DIR)/readaot"
	@echo ""
	@echo "  test           run the spec tests (tests/*.wast) on riscv32: wast2json,"
	@echo "                 then $(RV32_BUILD_DIR)/run_tests under qemu-riscv32, five"
	@echo "                 times: RV32IMC code (the default), RV32IM (--no-rvc),"
	@echo "                 allocating from very few registers (--stress-regs),"
	@echo "                 with the long branch forms everywhere (--long-branches)"
	@echo "                 and with the static allocator in one buffer"
	@echo "                 (--work-size)"
	@echo ""
	@echo "  iwasm          build WAMR's iwasm for riscv32 Linux with RV32_CC, to run"
	@echo "                 AOT files: qemu-riscv32 $(IWASM_BUILD_DIR)/iwasm file.aot"
	@echo ""
	@echo "  rv32-cc-check  check that RV32_CC exists and targets the soft-float"
	@echo "                 ABI (-mabi=ilp32); run before every riscv32 build"
	@echo ""
	@echo "  test-bench     run every benchmark module (bench/.../modules) on riscv32"
	@echo "                 under qemu-riscv32: compiled by $(BUILD_DIR)/wasmc (default,"
	@echo "                 --no-rvc, --long-branches, --stress-regs) and run by"
	@echo "                 $(IWASM_BUILD_DIR)/iwasm, each result must equal WAMR's"
	@echo "                 interpreter on the .wasm"
	@echo ""
	@echo "  test-asan      compile all the spec-test and benchmark modules with an"
	@echo "                 ASan + UBSan host wasmc ($(ASAN_BUILD_DIR)); fails on a"
	@echo "                 sanitizer report, a crash or a benchmark that does not compile"
	@echo ""
	@echo "  coverage       line/function coverage of $(SRC_DIR)/ over all the spec-test"
	@echo "                 and benchmark modules (gcov + lcov); HTML in"
	@echo "                 $(COV_BUILD_DIR)/html/index.html"
	@echo ""
	@echo "  format         format the C sources in place with clang-format"
	@echo ""
	@echo "  format-check   check the formatting without changing files"
	@echo ""
	@echo "  infer          static analysis with Infer: clean, then capture a full"
	@echo "                 build ($(MAKE) all); report in infer-out/report.txt"
	@echo ""
	@echo "  tidy           clang-tidy on the host sources (checks in .clang-tidy)"
	@echo ""
	@echo "  cppcheck       cppcheck (all checks) on the host sources; fails on a finding"
	@echo ""
	@echo "  analyze        GCC -fanalyzer on the host sources; fails on a finding"
	@echo ""
	@echo "  clean          remove $(BUILD_DIR)/, WAMR's build included"
	@echo ""
	@echo "  help           show this help"
	@echo ""
	@echo "Variables (on the command line, e.g. make test RV32_CC=..., or in a"
	@echo "config.mk next to the Makefile, which is not in the repository):"
	@echo "  RV32_CC        riscv32 Linux GCC for the soft-float ABI, for make iwasm and test"
	@echo "                 (now $(RV32_CC))"
	@echo "  CC             host C compiler (now $(CC))"
	@echo "  BUILD_DIR      where the builds go (now $(BUILD_DIR))"

# ----- Build rules -----

# Rules to build a host wasmc in directory $(1) with extra flags $(2).
# Instantiated below with $(eval $(call ...)) for the normal, ASan and coverage
# builds; $$ delays expansion until eval.
define host_wasmc
$(1)/wasmc: $(patsubst $(SRC_DIR)/%.c, $(1)/%.o, $(SRCS)) $(1)/main.o
	$$(CC) $$(CFLAGS) $$(HOST_FLAGS) $(2) $$^ -o $$@

$(1)/main.o: main.c | $(1)
	$$(CC) $$(CFLAGS) $$(HOST_FLAGS) $(2) $$(APP_INCLUDES) -c $$< -o $$@

$(1)/%.o: $$(SRC_DIR)/%.c | $(1)
	$$(CC) $$(CFLAGS) $$(HOST_FLAGS) $(2) $$(LIB_INCLUDES) -c $$< -o $$@
endef

$(eval $(call host_wasmc,$(BUILD_DIR),))
$(eval $(call host_wasmc,$(ASAN_BUILD_DIR),$(ASAN_FLAGS)))
$(eval $(call host_wasmc,$(COV_BUILD_DIR),$(COV_FLAGS)))

$(BUILD_DIR)/readaot.o: readaot.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD_DIR)/readaot: $(BUILD_DIR)/readaot.o | $(BUILD_DIR)
	$(CC) $(CFLAGS) $< -o $@

$(RV32_BUILD_DIR)/run_tests: $(RV32_BUILD_DIR)/run_tests.o $(RV32_BUILD_DIR)/libwasmc.a $(WAMR_BUILD_DIR)/libiwasm.a
	$(RV32_CC) $(CFLAGS) -static $^ -o $@ -lm

$(RV32_BUILD_DIR)/run_tests.o: run_tests.c $(RV32_CC_STAMP)
	$(RV32_CC) $(CFLAGS) $(APP_INCLUDES) -I$(WAMR_DIR)/core/iwasm/include -c $< -o $@

$(RV32_BUILD_DIR)/libwasmc.a: $(RV32_OBJS) | $(RV32_BUILD_DIR)
	$(AR) rcs $@ $^

$(RV32_BUILD_DIR)/%.o: $(SRC_DIR)/%.c $(RV32_CC_STAMP)
	$(RV32_CC) $(CFLAGS) $(LIB_INCLUDES) -c $< -o $@

$(RV32_CC_STAMP): FORCE | $(RV32_BUILD_DIR) rv32-cc-check
	@echo '$(RV32_CC)' | cmp -s - $@ || echo '$(RV32_CC)' > $@

$(WAMR_BUILD_DIR)/libiwasm.a: $(RV32_CC_STAMP)
	rm -rf $(WAMR_BUILD_DIR)
	cmake -S $(WAMR_DIR) -B $(WAMR_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(RV32_CC) \
		-DWAMR_BUILD_TARGET=RISCV32_ILP32 \
		-DWAMR_BUILD_INTERP=0 \
		-DWAMR_BUILD_SIMD=0 \
		-DWAMR_BUILD_LIBC_WASI=0 \
		-DWAMR_BUILD_LIBC_BUILTIN=0
	cmake --build $(WAMR_BUILD_DIR) -j$(shell nproc)

$(IWASM_BUILD_DIR)/iwasm: $(RV32_CC_STAMP)
	rm -rf $(IWASM_BUILD_DIR)
	cmake -S $(WAMR_DIR)/product-mini/platforms/linux -B $(IWASM_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(RV32_CC) \
		-DWAMR_BUILD_TARGET=RISCV32_ILP32 \
		-DWAMR_BUILD_LIBC_WASI=0 \
		-DWAMR_BUILD_SIMD=0 \
		-DCMAKE_EXE_LINKER_FLAGS=-static \
		-DCMAKE_C_FLAGS="-DBH_HAS_DLFCN=0 -Wno-discarded-qualifiers"
	cmake --build $(IWASM_BUILD_DIR) -j$(shell nproc)

$(ANALYZE_BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(ANALYZE_BUILD_DIR)
	$(CC) $(CFLAGS) $(HOST_FLAGS) $(ANALYZE_FLAGS) $(LIB_INCLUDES) -c $< -o $@

$(ANALYZE_BUILD_DIR)/%.o: %.c | $(ANALYZE_BUILD_DIR)
	$(CC) $(CFLAGS) $(HOST_FLAGS) $(ANALYZE_FLAGS) $(APP_INCLUDES) -c $< -o $@

$(BUILD_DIR) $(RV32_BUILD_DIR) $(ASAN_BUILD_DIR) $(COV_BUILD_DIR) $(ANALYZE_BUILD_DIR):
	mkdir -p $@

FORCE:

-include $(wildcard $(BUILD_DIR)/*.d $(BUILD_DIR)/*/*.d)

.PHONY: all help clean test test-bench iwasm rv32-cc-check FORCE test-asan coverage format format-check infer tidy cppcheck analyze
