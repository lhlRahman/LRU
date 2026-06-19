#pragma once

#include <cstddef>
#include <list>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace lru {

// Single-threaded, *exact* LRU cache. This holds no synchronization of its
// own; the concurrent strategies (MutexLru, ShardedLru) compose this type and
// add locking around it. Keeping the data-structure logic in one place means
// the tricky eviction code is written and tested exactly once.
//
// Design decisions (see README for the reasoning):
//   * get() on a hit moves the key to most-recently-used.
//   * get() on a miss has NO side effects (no insertion, no recency change).
//   * put() on an existing key updates the value AND refreshes recency.
//   * capacity must be >= 1.
//
// Complexity: get/put/erase are O(1) (hash lookup + constant-time list splice).
template <class K, class V>
class LruCore {
 public:
  explicit LruCore(std::size_t capacity) : capacity_(capacity) {
    if (capacity_ == 0) {
      throw std::invalid_argument("LruCore: capacity must be >= 1");
    }
    index_.reserve(capacity_);
  }

  // Returns the value on a hit and marks the key most-recently-used.
  // Returns std::nullopt on a miss, with no observable side effects.
  std::optional<V> get(const K& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return std::nullopt;
    }
    // Splice the node to the front of the recency list (O(1), no allocation).
    order_.splice(order_.begin(), order_, it->second);
    return it->second->second;
  }

  // Inserts a new key or updates an existing one. Either way the key becomes
  // most-recently-used. If this pushes size past capacity, the least-recently
  // -used entry is evicted.
  void put(const K& key, V value) {
    auto it = index_.find(key);
    if (it != index_.end()) {
      it->second->second = std::move(value);
      order_.splice(order_.begin(), order_, it->second);
      return;
    }
    order_.emplace_front(key, std::move(value));
    index_.emplace(key, order_.begin());
    if (index_.size() > capacity_) {
      evict_lru();
    }
  }

  // Removes a key if present. Returns true if something was removed.
  bool erase(const K& key) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return false;
    }
    order_.erase(it->second);
    index_.erase(it);
    return true;
  }

  // Reads a value WITHOUT touching recency. Handy for tests/inspection where
  // you want to assert presence without perturbing the LRU order.
  std::optional<V> peek(const K& key) const {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return std::nullopt;
    }
    return it->second->second;
  }

  std::size_t size() const { return index_.size(); }
  std::size_t capacity() const { return capacity_; }

 private:
  using ListType = std::list<std::pair<K, V>>;  // front = MRU, back = LRU

  void evict_lru() {
    auto victim = std::prev(order_.end());  // tail == least recently used
    index_.erase(victim->first);
    order_.pop_back();
  }

  std::size_t capacity_;
  ListType order_;
  std::unordered_map<K, typename ListType::iterator> index_;
};

}  // namespace lru
