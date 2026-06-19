#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "lru/lru_core.hpp"

namespace lru {

// Strategy 2 (deliberate): shard the keyspace across N independently-locked
// partitions. A key is routed to exactly one shard by its hash, so operations
// on keys in different shards proceed in parallel. Contention drops by roughly
// 1/N as long as keys spread evenly across shards.
//
// Capacity and ShardCount are compile-time template parameters. Because N is a
// compile-time constant, `std::hash(key) % N` strength-reduces to cheap bit ops
// (for N == 16 it's a single bitwise AND), so routing costs almost nothing.
//
// Routing caveat (a known, accepted tradeoff): we route with a bare
// `std::hash(key) % N` and no extra bit-mixing. For STRING/byte keys std::hash
// is a real hash and this is fine. For INTEGER keys std::hash is the identity,
// so with a power-of-two N this is effectively "the low bits of the key" --
// keys strided by a multiple of N (e.g. power-of-two-aligned ids) would pile
// onto one shard. The workloads here use random/sequential keys, which spread
// fine. If adversarial / aligned integer keys were a concern, the fix is either
// a prime N (coprime to common strides) or running the hash through an
// avalanche mix before the modulo -- neither changes the rest of the design.
//
// The deeper tradeoff: recency is tracked PER SHARD, so eviction is N
// independent LRUs, not one global LRU. The victim on insert is the LRU *of
// that shard*, which may be more recently used than some entry in another
// shard; and capacity is partitioned up front, so a hot shard can evict while a
// cold shard sits half-empty. This is the price of not serializing every op on
// one lock. Capacity is also baked into the type, so it can't be sized at
// runtime (ShardedLru<...,1000> and ShardedLru<...,2000> are distinct types).
template <class K, class V, std::size_t Capacity, std::size_t ShardCount = 16>
class ShardedLru {
  static_assert(Capacity >= 1, "ShardedLru: capacity must be >= 1");

  // Never more shards than slots, so every shard gets >= 1.
  static constexpr std::size_t kShards =
      ShardCount < 1 ? 1 : (ShardCount > Capacity ? Capacity : ShardCount);

 public:
  ShardedLru() {
    for (std::size_t i = 0; i < kShards; ++i) {
      // Spread capacity as evenly as possible: the first (Capacity % kShards)
      // shards each get one extra slot.
      std::size_t cap = Capacity / kShards + (i < Capacity % kShards ? 1u : 0u);
      // deque keeps element addresses stable and never moves on growth, which
      // matters because std::mutex is neither movable nor copyable. It also
      // avoids a separate heap allocation + pointer-chase per shard.
      shards_.emplace_back(cap);
    }
  }

  std::optional<V> get(const K& key) {
    Shard& s = shard_for(key);
    std::lock_guard<std::mutex> guard(s.mutex);
    return s.core.get(key);
  }

  void put(const K& key, V value) {
    Shard& s = shard_for(key);
    std::lock_guard<std::mutex> guard(s.mutex);
    s.core.put(key, std::move(value));
  }

  bool erase(const K& key) {
    Shard& s = shard_for(key);
    std::lock_guard<std::mutex> guard(s.mutex);
    return s.core.erase(key);
  }

  // Reads a value without touching recency (for tests/inspection).
  std::optional<V> peek(const K& key) const {
    Shard& s = shard_for(key);
    std::lock_guard<std::mutex> guard(s.mutex);
    return s.core.peek(key);
  }

  // Best-effort snapshot: locks each shard in turn, so the total can reflect a
  // moment that never existed atomically. Fine for tests/metrics, not a
  // linearization point.
  std::size_t size() const {
    std::size_t total = 0;
    for (const auto& s : shards_) {
      std::lock_guard<std::mutex> guard(s.mutex);
      total += s.core.size();
    }
    return total;
  }

  // Capacity is partitioned exactly, so the sum of shard capacities == Capacity.
  static constexpr std::size_t capacity() { return Capacity; }
  static constexpr std::size_t shard_count() { return kShards; }

 private:
  struct Shard {
    explicit Shard(std::size_t cap) : core(cap) {}
    mutable std::mutex mutex;
    LruCore<K, V> core;
  };

  // Route by modulo of a compile-time-constant count. For N == 16 the modulo
  // compiles to a single bitwise AND. See the routing caveat above.
  Shard& shard_for(const K& key) const {
    return shards_[std::hash<K>{}(key) % kShards];
  }

  // mutable: peek()/size() are logically const but must lock and reach shards.
  mutable std::deque<Shard> shards_;
};

}  // namespace lru
