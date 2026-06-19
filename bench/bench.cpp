// Throughput benchmark for the LRU strategies.
//
// Each worker thread runs a tight get/put loop over a shared keyspace sized to
// force overlap (and therefore lock contention) plus continuous eviction. We
// report aggregate throughput (millions of ops/sec) at several thread counts
// and the scaling factor relative to a single thread.
//
// Capacity is a compile-time template parameter of the caches, so each
// working-set size is its own instantiation (see main). Workload knobs that
// stay runtime: keyspace, get/put mix, and duration.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "lru/mutex_lru.hpp"
#include "lru/sharded_lru.hpp"

namespace {

struct Config {
  std::uint64_t key_space = 200000;
  int put_pct = 10;
  int duration_ms = 1500;
};

// Keeps the optimizer from deleting the get() results.
std::atomic<std::uint64_t> g_sink{0};

template <class Cache>
double run_cell(int n_threads, const Config& cfg) {
  Cache cache;
  // Warm the cache so gets actually hit and we measure steady state.
  for (std::uint64_t k = 0; k < Cache::capacity(); ++k) cache.put(k, k);

  std::atomic<bool> start{false};
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> total_ops{0};
  std::vector<std::thread> threads;

  for (int t = 0; t < n_threads; ++t) {
    threads.emplace_back([&, t] {
      std::uint64_t state = 0x9e3779b97f4a7c15ULL * (t + 1) + 1;
      std::uint64_t local_ops = 0;
      std::uint64_t checksum = 0;
      while (!start.load(std::memory_order_acquire)) {
      }
      while (true) {
        // Check the stop flag occasionally to keep the atomic out of the hot
        // path; do a fixed batch between checks.
        for (int b = 0; b < 256; ++b) {
          state ^= state << 13;
          state ^= state >> 7;
          state ^= state << 17;
          std::uint64_t key = state % cfg.key_space;
          if (static_cast<int>(state % 100) < cfg.put_pct) {
            cache.put(key, state);
          } else {
            auto v = cache.get(key);
            if (v) checksum += *v;
          }
        }
        local_ops += 256;
        if (stop.load(std::memory_order_acquire)) break;
      }
      total_ops.fetch_add(local_ops, std::memory_order_relaxed);
      g_sink.fetch_add(checksum, std::memory_order_relaxed);
    });
  }

  auto t0 = std::chrono::steady_clock::now();
  start.store(true, std::memory_order_release);
  std::this_thread::sleep_for(std::chrono::milliseconds(cfg.duration_ms));
  stop.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  auto t1 = std::chrono::steady_clock::now();

  double secs = std::chrono::duration<double>(t1 - t0).count();
  return static_cast<double>(total_ops.load()) / secs / 1e6;  // Mops/s
}

template <class MutexT, class ShardT>
void print_table(const char* label, const Config& cfg) {
  const int thread_counts[] = {1, 4, 8, 16};

  std::printf("### %s\n", label);
  std::printf("Workload: keyspace=%llu capacity=%zu mix=%d%%put/%d%%get dur=%dms/cell\n\n",
              static_cast<unsigned long long>(cfg.key_space), MutexT::capacity(),
              cfg.put_pct, 100 - cfg.put_pct, cfg.duration_ms);

  std::printf("| threads | MutexLru (Mops/s) | scale | ShardedLru (Mops/s) | scale |\n");
  std::printf("|--------:|------------------:|------:|--------------------:|------:|\n");

  double mutex_base = 0, sharded_base = 0;
  for (int n : thread_counts) {
    double m = run_cell<MutexT>(n, cfg);
    double s = run_cell<ShardT>(n, cfg);
    if (n == 1) {
      mutex_base = m;
      sharded_base = s;
    }
    std::printf("| %7d | %17.2f | %4.2fx | %19.2f | %4.2fx |\n", n, m,
                mutex_base > 0 ? m / mutex_base : 1.0, s,
                sharded_base > 0 ? s / sharded_base : 1.0);
  }
  std::printf("\n");
}

}  // namespace

int main(int argc, char** argv) {
  int duration_ms = 1500;
  if (argc > 1) duration_ms = std::atoi(argv[1]);  // optional: ms per cell

  unsigned hw = std::thread::hardware_concurrency();
  std::printf("hardware_concurrency = %u\n\n", hw);

  // Large working set (~8-10 MB): exceeds cache, so it exposes memory latency.
  Config large;
  large.key_space = 200000;
  large.duration_ms = duration_ms;
  print_table<lru::MutexLru<std::uint64_t, std::uint64_t, 100000>,
              lru::ShardedLru<std::uint64_t, std::uint64_t, 100000>>(
      "Large working set (memory-bound)", large);

  // Small working set (~200 KB): fits in cache, so the only difference between
  // strategies is synchronization cost. If throughput jumps vs the large run,
  // the large run was memory-latency bound, not lock bound.
  Config small;
  small.key_space = 4000;
  small.duration_ms = duration_ms;
  print_table<lru::MutexLru<std::uint64_t, std::uint64_t, 2000>,
              lru::ShardedLru<std::uint64_t, std::uint64_t, 2000>>(
      "Small working set (cache-resident, isolates locking)", small);

  // Touch the sink so it cannot be optimized out.
  std::printf("\n(checksum sink = %llu)\n",
              static_cast<unsigned long long>(g_sink.load()));
  return 0;
}
