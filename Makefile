# Concurrent LRU cache — build, test (incl. sanitizers + fuzz), and benchmark.
#
# Everything is header-only under include/, so each target compiles a single
# translation unit. No CMake, no external deps: just `make` and a C++17 clang
# or g++. Override the compiler with `make CXX=g++`.

CXX      ?= clang++
STD       = -std=c++17
WARN      = -Wall -Wextra -Wpedantic
INC       = -Iinclude
THREADS   = -pthread
BUILD     = build

# UBSan should abort, not silently continue, so a violation fails the run.
UBSAN     = -fsanitize=undefined -fno-sanitize-recover=undefined
SAN_COMMON = -g -fno-omit-frame-pointer -O1

TEST_SRC  = tests/test_main.cpp
FUZZ_SRC  = fuzz/fuzz_lru.cpp
BENCH_SRC = bench/bench.cpp

.PHONY: all test tsan asan ubsan fuzz fuzz-libfuzzer bench clean

# Default: build + run the plain test suite, the standalone fuzzer, and the
# benchmark is left out (it takes ~12s) — run `make bench` explicitly.
all: test

$(BUILD):
	mkdir -p $(BUILD)

# ---- Functional tests (optimized, no sanitizer) ---------------------------
test: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(THREADS) -O2 $(TEST_SRC) -o $(BUILD)/lru_tests
	./$(BUILD)/lru_tests

# ---- ThreadSanitizer + UBSan (the concurrency correctness gate) -----------
tsan: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(THREADS) $(SAN_COMMON) -fsanitize=thread $(UBSAN) \
		$(TEST_SRC) -o $(BUILD)/lru_tests_tsan
	./$(BUILD)/lru_tests_tsan

# ---- AddressSanitizer + UBSan (memory + UB on the same tests) -------------
# Note: ASan and TSan cannot be combined, hence separate targets.
asan: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(THREADS) $(SAN_COMMON) -fsanitize=address $(UBSAN) \
		$(TEST_SRC) -o $(BUILD)/lru_tests_asan
	./$(BUILD)/lru_tests_asan

# ---- UBSan only (optimized) -----------------------------------------------
ubsan: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(THREADS) -O2 -g $(UBSAN) \
		$(TEST_SRC) -o $(BUILD)/lru_tests_ubsan
	./$(BUILD)/lru_tests_ubsan

# ---- Fuzzing: portable standalone driver (works with any compiler) --------
# Differential fuzz of the LRU core vs a reference oracle, under ASan+UBSan.
fuzz: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(SAN_COMMON) -fsanitize=address $(UBSAN) \
		$(FUZZ_SRC) -o $(BUILD)/lru_fuzz
	./$(BUILD)/lru_fuzz

# ---- Fuzzing: coverage-guided libFuzzer (needs LLVM clang, not Apple clang)
# Apple clang does NOT ship libFuzzer. Use e.g. `brew install llvm` then:
#   make fuzz-libfuzzer CXX=/opt/homebrew/opt/llvm/bin/clang++
# Runs for 60s by default; pass FUZZ_TIME=... to change.
FUZZ_TIME ?= 60
fuzz-libfuzzer: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) -DLRU_LIBFUZZER -g -O1 \
		-fsanitize=fuzzer,address,undefined \
		$(FUZZ_SRC) -o $(BUILD)/lru_libfuzzer
	mkdir -p $(BUILD)/corpus
	./$(BUILD)/lru_libfuzzer -max_total_time=$(FUZZ_TIME) $(BUILD)/corpus

# ---- Benchmark (fully optimized) ------------------------------------------
bench: $(BUILD)
	$(CXX) $(STD) $(WARN) $(INC) $(THREADS) -O3 -DNDEBUG $(BENCH_SRC) -o $(BUILD)/bench
	./$(BUILD)/bench

clean:
	rm -rf $(BUILD)
