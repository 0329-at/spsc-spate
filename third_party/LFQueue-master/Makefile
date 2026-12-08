.PHONY: all build build-clang run run-clang clean \
check-sanity \
dro-asm dro-run perf-dro \
lf-asm lf-run perf-lf \
rigtorp-asm rigtorp-run perf-rigtorp

BUILD_DIR = build
CLANG_BUILD_DIR = build-clang

PRODUCER_CORE ?= 2
CONSUMER_CORE ?= 4

PAYLOAD ?= 32

all: build

build:
	@if [ ! -d "$(BUILD_DIR)" ]; then \
		CC=gcc CXX=g++ \
		cmake -B $(BUILD_DIR) -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DPAYLOAD_SIZE=$(PAYLOAD); \
	fi
	ninja -C $(BUILD_DIR)

build-clang:
	@if [ ! -d "$(CLANG_BUILD_DIR)" ]; then \
		CC=clang-22 CXX=clang++-22 \
		cmake -B $(CLANG_BUILD_DIR) -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DPAYLOAD_SIZE=$(PAYLOAD); \
	fi
	ninja -C $(CLANG_BUILD_DIR)


run: build
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	./$(BUILD_DIR)/bench \
	$(PRODUCER_CORE) $(CONSUMER_CORE)

run-clang: build-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	./$(CLANG_BUILD_DIR)/bench \
	$(PRODUCER_CORE) $(CONSUMER_CORE)

clean:
	rm -rf $(BUILD_DIR)

clean-clang:
	rm -rf $(CLANG_BUILD_DIR)

check-sanity:
	mkdir -p build_tsan
	cd build_tsan && cmake .. -G Ninja -DCMAKE_BUILD_TYPE=TSAN
	ninja -C build_tsan
	@echo "Running Thread Sanitizer check..."
	setarch $(shell uname -m) -R ./build_tsan/bench

#  DRO ASM 

dro-asm: build
	ninja -C $(BUILD_DIR) dro_asm_bench
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/dro_dump.asm"

dro-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) dro_asm_bench
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/dro_dump.asm"

dro-run: dro-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/dro_asm_bench $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-dro: dro-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/dro_asm_bench

perf-dro-clang: dro-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/dro_asm_bench

#  DRO 	Compiler-Diff ASM 

dro-compiler-diff-asm: build
	ninja -C $(BUILD_DIR) dro_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/dro_dump.asm"

dro-compiler-diff-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) dro_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/dro_dump.asm"

dro-compiler-diff-run: dro-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/dro_asm_bench_compiler_diff $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-compiler-diff-dro: dro-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/dro_asm_bench_compiler_diff

perf-compiler-diff-dro-clang: dro-compiler-diff-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e \
	cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/dro_asm_bench_compiler_diff

#  LFQUEUE ASM 

lf-asm: build
	ninja -C $(BUILD_DIR) lfqueue_asm_bench
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/lfqueue_dump.asm"

lf-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) lfqueue_asm_bench
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/lfqueue_dump.asm"
lf-run: lf-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/lfqueue_asm_bench $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-lf: lf-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/lfqueue_asm_bench

perf-lf-clang: lf-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e \
	cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/lfqueue_asm_bench

record-lf: lf-asm
	sudo perf record \
	-F 9999 \
	-g \
	-o lfqueue_gcc.data \
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	./$(BUILD_DIR)/lfqueue_asm_bench $(PRODUCER_CORE) $(CONSUMER_CORE)

record-lf-clang: lf-asm-clang
	sudo perf record \
	-F 9999 \
	-g \
	-o lfqueue_clang.data \
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	./$(CLANG_BUILD_DIR)/lfqueue_asm_bench $(PRODUCER_CORE) $(CONSUMER_CORE)

flame-lf:
	sudo perf script -i lfqueue_gcc.data > lfqueue_gcc.script
	FlameGraph/stackcollapse-perf.pl lfqueue_gcc.script > lfqueue_gcc.folded
	FlameGraph/flamegraph.pl lfqueue_gcc.folded > lfqueue_gcc.svg

flame-lf-clang:
	sudo perf script -i lfqueue_clang.data > lfqueue_clang.script
	FlameGraph/stackcollapse-perf.pl lfqueue_clang.script > lfqueue_clang.folded
	FlameGraph/flamegraph.pl lfqueue_clang.folded > lfqueue_clang.svg

#  LFQUEUE Compiler-Diff ASM 

lf-compiler-diff-asm: build
	ninja -C $(BUILD_DIR) lfqueue_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/lfqueue_compiler_diff_dump.asm"

lf-compiler-diff-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) lfqueue_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/lfqueue_compiler_diff_dump.asm"
lf-compiler-diff-run: lf-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/lfqueue_asm_bench_compiler_diff $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-compiler-diff-lf: lf-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/lfqueue_asm_bench_compiler_diff

perf-compiler-diff-lf-clang: lf-compiler-diff-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e \
	cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/lfqueue_asm_bench_compiler_diff

#rigtorp asm
rigtorp-asm: build
	ninja -C $(BUILD_DIR) rigtorp_asm_bench
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/rigtorp_dump.asm"

rigtorp-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) rigtorp_asm_bench
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/rigtorp_dump.asm"

rigtorp-run: rigtorp-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/rigtorp_asm_bench $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-rigtorp: rigtorp-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/rigtorp_asm_bench

perf-rigtorp-clang: rigtorp-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e \
	cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/rigtorp_asm_bench

# Rigtorp Compiler-diff ASM

rigtorp-compiler-diff-asm: build
	ninja -C $(BUILD_DIR) rigtorp_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(BUILD_DIR)/rigtorp_compiler_diff_dump.asm"

rigtorp-compiler-diff-asm-clang: build-clang
	ninja -C $(CLANG_BUILD_DIR) rigtorp_asm_bench_compiler_diff
	@echo "Generated:"
	@echo " - $(CLANG_BUILD_DIR)/rigtorp_compiler_diff_dump.asm"

rigtorp-compiler-diff-run: rigtorp-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) ./$(BUILD_DIR)/rigtorp_asm_bench_compiler_diff $(PRODUCER_CORE) $(CONSUMER_CORE)

perf-compiler-diff-rigtorp: rigtorp-compiler-diff-asm
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(BUILD_DIR)/rigtorp_asm_bench_compiler_diff

perf-compiler-diff-rigtorp-clang: rigtorp-compiler-diff-asm-clang
	taskset -c $(PRODUCER_CORE),$(CONSUMER_CORE) \
	perf stat -e \
	cycles,instructions,branches,branch-misses,cache-references,cache-misses \
	./$(CLANG_BUILD_DIR)/rigtorp_asm_bench_compiler_diff