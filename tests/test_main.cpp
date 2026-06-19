// Dependency-free test suite for the LRU caches.
//
// We deliberately avoid a test framework (GoogleTest/Catch) to keep the
// "clone and build with nothing installed" promise. The harness below is a few
// lines: a CHECK macro that records failures and a list of test functions.
//
// Tests are grouped:
//   1. Single-threaded correctness + the two interface judgment calls.
//   2. Concurrent invariants (run against BOTH strategies):
//        - value integrity   : no torn/garbage values under data races
//        - capacity bound     : size never exceeds capacity
//        - eviction-under-load: hot keys are never evicted (fails if recency
//                               order is wrong under concurrency)

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "lru/mutex_lru.hpp"
#include "lru/sharded_lru.hpp"

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      ++g_failures;                                                        \
      std::printf("  FAIL %s:%d  CHECK(%s)\n", __FILE__, __LINE__, #cond); \
    }                                                                      \
  } while (0)

// ---------------------------------------------------------------------------
// 1. Single-threaded correctness
// ---------------------------------------------------------------------------

void test_basic_get_put() {
  lru::LruCore<int, int> c(2);
  CHECK(!c.get(1).has_value());  // miss
  c.put(1, 10);
  c.put(2, 20);
  CHECK(c.get(1).value() == 10);
  CHECK(c.get(2).value() == 20);
  CHECK(c.size() == 2);
  CHECK(c.capacity() == 2);
}

void test_eviction_is_lru() {
  lru::LruCore<int, int> c(2);
  c.put(1, 1);
  c.put(2, 2);
  c.put(3, 3);              // capacity 2 -> evict LRU, which is key 1
  CHECK(!c.peek(1).has_value());
  CHECK(c.peek(2).has_value());
  CHECK(c.peek(3).has_value());
  CHECK(c.size() == 2);
}

// Judgment call A: get on a hit refreshes recency.
void test_get_refreshes_recency() {
  lru::LruCore<int, int> c(2);
  c.put(1, 1);
  c.put(2, 2);
  CHECK(c.get(1).value() == 1);  // 1 is now MRU, 2 is LRU
  c.put(3, 3);                   // evicts the LRU, which is now key 2
  CHECK(c.peek(1).has_value());  // survived because get() refreshed it
  CHECK(!c.peek(2).has_value());
  CHECK(c.peek(3).has_value());
}

// Judgment call B: a miss has no side effects.
void test_miss_has_no_side_effects() {
  lru::LruCore<int, int> c(2);
  c.put(1, 1);
  c.put(2, 2);
  CHECK(!c.get(999).has_value());  // miss must not insert or evict
  CHECK(c.size() == 2);
  CHECK(c.peek(1).has_value());
  CHECK(c.peek(2).has_value());
}

// Judgment call (also stated in README): updating an existing key via put
// refreshes recency.
void test_put_update_refreshes_recency() {
  lru::LruCore<int, int> c(2);
  c.put(1, 1);
  c.put(2, 2);
  c.put(1, 100);                       // update key 1 -> now MRU, key 2 is LRU
  CHECK(c.peek(1).value() == 100);     // value updated
  c.put(3, 3);                         // evicts LRU == key 2
  CHECK(c.peek(1).has_value());
  CHECK(!c.peek(2).has_value());
  CHECK(c.peek(3).has_value());
}

void test_erase() {
  lru::LruCore<int, int> c(2);
  c.put(1, 1);
  CHECK(c.erase(1));
  CHECK(!c.erase(1));  // erasing twice is a no-op the second time
  CHECK(!c.peek(1).has_value());
  CHECK(c.size() == 0);
}

void test_capacity_must_be_positive() {
  bool threw = false;
  try {
    lru::LruCore<int, int> c(0);
    (void)c;
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  CHECK(threw);
}

// Exact, ordered eviction sequence — single-threaded ground truth.
void test_exact_eviction_sequence() {
  lru::LruCore<int, int> c(3);
  for (int i = 1; i <= 3; ++i) c.put(i, i);  // resident: 1,2,3 (1=LRU)
  c.get(1);                                  // resident order LRU->MRU: 2,3,1
  c.put(4, 4);                               // evict 2 -> 3,1,4
  CHECK(!c.peek(2).has_value());
  c.put(5, 5);                               // evict 3 -> 1,4,5
  CHECK(!c.peek(3).has_value());
  CHECK(c.peek(1).has_value());
  CHECK(c.peek(4).has_value());
  CHECK(c.peek(5).has_value());
}

void test_sharded_capacity_distribution() {
  // 8 shards over capacity 100: total capacity preserved despite the uneven
  // split (some shards get one extra slot).
  lru::ShardedLru<int, int, /*capacity=*/100, /*shards=*/8> c;
  CHECK(c.capacity() == 100);
  CHECK(c.shard_count() == 8);

  // Request 16 against capacity 3: clamped to 3 (never more shards than slots).
  lru::ShardedLru<int, int, /*capacity=*/3, /*shards=*/16> small;
  CHECK(small.shard_count() == 3);
  CHECK(small.capacity() == 3);  // total capacity preserved
}

// ---------------------------------------------------------------------------
// 2. Concurrent tests (templated over the cache strategy)
// ---------------------------------------------------------------------------

// A deterministic key->value mapping. Every thread that writes key k writes the
// SAME value, so any get that returns a value other than mix(k) means the read
// or write tore — a data race the assertion (and TSan) will catch.
std::uint64_t mix(std::uint64_t k) {
  k ^= k >> 33;
  k *= 0xff51afd7ed558ccdULL;
  k ^= k >> 33;
  return k | 1;  // nonzero so it can't be confused with a default-constructed 0
}

// Value integrity + capacity bound under heavy contention.
template <class Cache>
void concurrent_value_integrity(const char* name) {
  constexpr std::uint64_t kKeySpace = 4096;
  constexpr int kThreads = 8;
  constexpr int kOpsPerThread = 200000;
  Cache cache;  // capacity is baked into the type (1024, see main)

  std::atomic<bool> start{false};
  std::atomic<int> torn{0};
  std::atomic<int> over_capacity{0};
  std::vector<std::thread> threads;

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      std::uint64_t state = 0x9e3779b97f4a7c15ULL * (t + 1);
      while (!start.load(std::memory_order_acquire)) {
      }
      for (int i = 0; i < kOpsPerThread; ++i) {
        // xorshift64 PRNG (no <random> overhead in the hot loop)
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        std::uint64_t key = state % kKeySpace;
        if ((state & 3u) == 0u) {
          cache.put(key, mix(key));
        } else {
          auto v = cache.get(key);
          if (v.has_value() && *v != mix(key)) {
            torn.fetch_add(1, std::memory_order_relaxed);
          }
        }
        if ((i & 0x3fff) == 0 && cache.size() > cache.capacity()) {
          over_capacity.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();

  std::printf("  [%s] torn=%d over_capacity=%d final_size=%zu cap=%zu\n", name,
              torn.load(), over_capacity.load(), cache.size(),
              cache.capacity());
  CHECK(torn.load() == 0);
  CHECK(over_capacity.load() == 0);
  CHECK(cache.size() <= cache.capacity());
}

// Eviction-order-under-load: the test that fails if recency handling is wrong
// concurrently, not just a single-threaded sanity check.
//
// Construction: a small HOT set is touched (get) by every thread on every
// round; between touches each thread inserts a stream of unique COLD keys.
// In a correct LRU, a hot key can only be evicted if `capacity` distinct other
// keys are accessed between two of its touches — which never happens here
// because every round re-touches the whole hot set. So all hot keys MUST still
// be resident at the end.
//
// This catches the classic bugs: get() not refreshing recency (hot keys go
// stale and the cold stream evicts them), evicting the MRU instead of the LRU,
// or any racy list corruption that scrambles order. The total number of cold
// inserts (kThreads * kRounds) is set far above capacity, so a broken cache
// drops hot keys and the final check fails loudly.
template <class Cache>
void concurrent_eviction_order(const char* name) {
  constexpr std::uint64_t kHot = 200;          // hot keys: 0 .. kHot-1
  constexpr std::uint64_t kColdBase = 1u << 20;
  constexpr std::size_t kCapacity = 2000;      // >> kHot, << total cold inserts
  constexpr int kThreads = 8;
  constexpr int kRounds = 3000;                // kThreads*kRounds == 24000 cold

  Cache cache;  // capacity baked into the type; guard it matches the reasoning
  CHECK(cache.capacity() == kCapacity);
  for (std::uint64_t k = 0; k < kHot; ++k) cache.put(k, mix(k));

  std::atomic<bool> start{false};
  std::atomic<long> hot_misses{0};
  std::vector<std::thread> threads;

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      std::uint64_t cold = kColdBase + static_cast<std::uint64_t>(t) * kRounds;
      while (!start.load(std::memory_order_acquire)) {
      }
      for (int r = 0; r < kRounds; ++r) {
        for (std::uint64_t k = 0; k < kHot; ++k) {
          if (!cache.get(k).has_value()) {
            hot_misses.fetch_add(1, std::memory_order_relaxed);
          }
        }
        cache.put(cold++, 0);  // one fresh cold key per round
      }
    });
  }
  start.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();

  // The strong assertion: every hot key survived the cold flood.
  long missing = 0;
  for (std::uint64_t k = 0; k < kHot; ++k) {
    if (!cache.peek(k).has_value()) ++missing;
  }
  std::printf("  [%s] hot_misses_during=%ld hot_missing_after=%ld\n", name,
              hot_misses.load(), missing);
  CHECK(hot_misses.load() == 0);
  CHECK(missing == 0);
}

}  // namespace

int main() {
  std::printf("== single-threaded ==\n");
  test_basic_get_put();
  test_eviction_is_lru();
  test_get_refreshes_recency();
  test_miss_has_no_side_effects();
  test_put_update_refreshes_recency();
  test_erase();
  test_capacity_must_be_positive();
  test_exact_eviction_sequence();
  test_sharded_capacity_distribution();

  std::printf("== concurrent: value integrity + capacity bound ==\n");
  concurrent_value_integrity<lru::MutexLru<std::uint64_t, std::uint64_t, 1024>>(
      "MutexLru");
  concurrent_value_integrity<lru::ShardedLru<std::uint64_t, std::uint64_t, 1024>>(
      "ShardedLru");

  std::printf("== concurrent: eviction order under load ==\n");
  concurrent_eviction_order<lru::MutexLru<std::uint64_t, std::uint64_t, 2000>>(
      "MutexLru");
  concurrent_eviction_order<lru::ShardedLru<std::uint64_t, std::uint64_t, 2000>>(
      "ShardedLru");

  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
