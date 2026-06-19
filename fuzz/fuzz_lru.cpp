// Model-based (differential) fuzzer for the LRU core logic.
//
// We drive a fuzzer-controlled byte stream as a sequence of get/put/erase
// operations against TWO implementations:
//   * the real cache:  lru::LruCore<uint32_t,uint32_t>  (list + hash map)
//   * an oracle model:  a deliberately naive vector-based LRU below
// After every operation we assert the two agree on the return value, on which
// keys are resident, on every resident value, and on size. Any divergence is a
// bug in the real cache (the oracle is dumb-but-obviously-correct).
//
// Scope: this fuzzes the single-threaded eviction/recency LOGIC, which both
// concurrent strategies reuse verbatim. Concurrency races are covered by the
// TSan stress tests, not here (libFuzzer is single-threaded by design).
//
// Build modes:
//   * Portable (any compiler): provides its own main() that generates random
//     inputs from a seeded PRNG and also replays files given on argv.
//   * libFuzzer (-DLRU_LIBFUZZER, needs an LLVM clang with -fsanitize=fuzzer):
//     omits main(); libFuzzer calls LLVMFuzzerTestOneInput for coverage-guided
//     fuzzing.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <vector>

#include "lru/lru_core.hpp"

namespace {

// Small keyspace so the fuzzer forces frequent collisions, updates, and
// evictions rather than wandering through unique keys.
constexpr std::uint32_t kKeySpace = 32;

// Oracle: an intentionally simple LRU, structurally different from LruCore.
// recency_ holds keys with the most-recently-used at the BACK.
class OracleLru {
 public:
  explicit OracleLru(std::size_t capacity) : capacity_(capacity) {}

  std::optional<std::uint32_t> get(std::uint32_t k) {
    auto it = vals_.find(k);
    if (it == vals_.end()) return std::nullopt;
    touch(k);
    return it->second;
  }

  void put(std::uint32_t k, std::uint32_t v) {
    auto it = vals_.find(k);
    if (it != vals_.end()) {
      it->second = v;
      touch(k);
      return;
    }
    vals_[k] = v;
    recency_.push_back(k);
    if (vals_.size() > capacity_) {
      std::uint32_t victim = recency_.front();  // least recently used
      recency_.erase(recency_.begin());
      vals_.erase(victim);
    }
  }

  bool erase(std::uint32_t k) {
    auto it = vals_.find(k);
    if (it == vals_.end()) return false;
    vals_.erase(it);
    recency_.erase(std::find(recency_.begin(), recency_.end(), k));
    return true;
  }

  std::optional<std::uint32_t> peek(std::uint32_t k) const {
    auto it = vals_.find(k);
    if (it == vals_.end()) return std::nullopt;
    return it->second;
  }

  std::size_t size() const { return vals_.size(); }

 private:
  void touch(std::uint32_t k) {
    recency_.erase(std::find(recency_.begin(), recency_.end(), k));
    recency_.push_back(k);
  }

  std::size_t capacity_;
  std::vector<std::uint32_t> recency_;
  std::unordered_map<std::uint32_t, std::uint32_t> vals_;
};

[[noreturn]] void fail(const std::uint8_t* data, std::size_t size,
                       const char* msg) {
  std::fprintf(stderr, "FUZZ MISMATCH: %s\ninput (%zu bytes): ", msg, size);
  for (std::size_t i = 0; i < size; ++i) std::fprintf(stderr, "%02x", data[i]);
  std::fprintf(stderr, "\n");
  std::abort();
}

}  // namespace

// Entry point shared by libFuzzer and the standalone driver.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
  if (size == 0) return 0;

  const std::size_t capacity = 1 + (data[0] % 16);  // capacity in [1, 16]
  lru::LruCore<std::uint32_t, std::uint32_t> real(capacity);
  OracleLru oracle(capacity);

  // Each op is 3 bytes: [op, key, value]. Stop when fewer than 3 remain.
  for (std::size_t i = 1; i + 2 < size; i += 3) {
    const std::uint8_t op = data[i] % 3;
    const std::uint32_t key = data[i + 1] % kKeySpace;
    const std::uint32_t val = data[i + 2];

    if (op == 0) {  // get (mutates recency)
      auto r = real.get(key);
      auto o = oracle.get(key);
      if (r != o) fail(data, size, "get result diverged");
    } else if (op == 1) {  // put
      real.put(key, val);
      oracle.put(key, val);
    } else {  // erase
      bool r = real.erase(key);
      bool o = oracle.erase(key);
      if (r != o) fail(data, size, "erase result diverged");
    }

    // Full-state cross-check: resident set, values, and size must match.
    if (real.size() != oracle.size()) fail(data, size, "size diverged");
    for (std::uint32_t k = 0; k < kKeySpace; ++k) {
      if (real.peek(k) != oracle.peek(k)) {
        fail(data, size, "resident set / value diverged");
      }
    }
  }
  return 0;
}

#ifndef LRU_LIBFUZZER
// Portable standalone driver: works with any compiler (no libFuzzer needed).
// Usage:
//   fuzz                 -> run kIters random cases from a fixed/env seed
//   fuzz <seed>          -> run kIters random cases from <seed>
//   fuzz file1 file2 ... -> replay specific inputs (e.g. a libFuzzer crash)
#include <cctype>
#include <fstream>

namespace {

std::vector<std::uint8_t> read_file(const char* path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<std::uint8_t>((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
}

bool looks_like_number(const char* s) {
  if (!s || !*s) return false;
  for (const char* p = s; *p; ++p) {
    if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  // Replay mode: any argv entry that is a path (not a bare number) is a file.
  bool replayed = false;
  for (int a = 1; a < argc; ++a) {
    if (looks_like_number(argv[a])) continue;
    auto bytes = read_file(argv[a]);
    std::printf("replaying %s (%zu bytes)\n", argv[a], bytes.size());
    LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
    replayed = true;
  }
  if (replayed) {
    std::printf("replay OK\n");
    return 0;
  }

  std::uint64_t seed = 0xC0FFEEULL;
  if (argc > 1 && looks_like_number(argv[1])) {
    seed = std::strtoull(argv[1], nullptr, 10);
  } else if (const char* env = std::getenv("LRU_FUZZ_SEED")) {
    seed = std::strtoull(env, nullptr, 10);
  }
  const int kIters = 300000;
  std::printf("standalone fuzz: seed=%llu iters=%d\n",
              static_cast<unsigned long long>(seed), kIters);

  std::uint64_t state = seed ? seed : 1;
  auto next = [&state]() -> std::uint64_t {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };

  std::vector<std::uint8_t> buf;
  for (int it = 0; it < kIters; ++it) {
    std::size_t len = 1 + (next() % 96);
    buf.resize(len);
    for (std::size_t i = 0; i < len; ++i) {
      buf[i] = static_cast<std::uint8_t>(next() & 0xff);
    }
    LLVMFuzzerTestOneInput(buf.data(), buf.size());
  }
  std::printf("standalone fuzz: %d iterations OK (seed=%llu)\n", kIters,
              static_cast<unsigned long long>(seed));
  return 0;
}
#endif  // LRU_LIBFUZZER
