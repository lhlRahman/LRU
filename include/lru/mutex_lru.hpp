#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>

#include "lru/lru_core.hpp"

namespace lru {

// Strategy 1 (baseline): a single global mutex around an exact LRU.
//
// Capacity is a compile-time template parameter (see ShardedLru and the README
// for the rationale and the tradeoff). The underlying LruCore stays runtime-
// sized; this wrapper just forwards the constant.
//
// Every operation — including get — takes the same lock, because in an LRU a
// get mutates recency order and is therefore a writer, not a reader. This is
// the simplest design that is obviously correct, and it gives a true global
// LRU. Its weakness is that all threads serialize on one lock; see ShardedLru
// for the contended-throughput answer.
template <class K, class V, std::size_t Capacity>
class MutexLru {
  static_assert(Capacity >= 1, "MutexLru: capacity must be >= 1");

 public:
  MutexLru() : core_(Capacity) {}

  std::optional<V> get(const K& key) {
    std::lock_guard<std::mutex> guard(mutex_);
    return core_.get(key);
  }

  void put(const K& key, V value) {
    std::lock_guard<std::mutex> guard(mutex_);
    core_.put(key, std::move(value));
  }

  bool erase(const K& key) {
    std::lock_guard<std::mutex> guard(mutex_);
    return core_.erase(key);
  }

  // Reads a value without touching recency (for tests/inspection).
  std::optional<V> peek(const K& key) const {
    std::lock_guard<std::mutex> guard(mutex_);
    return core_.peek(key);
  }

  std::size_t size() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return core_.size();
  }

  static constexpr std::size_t capacity() { return Capacity; }

 private:
  mutable std::mutex mutex_;
  LruCore<K, V> core_;
};

}  // namespace lru
