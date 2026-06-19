# Concurrent LRU Cache (C++17)

A thread-safe, bounded LRU cache with two interchangeable synchronization
strategies, verified under ThreadSanitizer / AddressSanitizer / UBSan and a
differential fuzzer, plus a throughput benchmark.

- **`LruCore`** — the single-threaded, exact LRU (hash map + intrusive recency
  list, all O(1)). No locking of its own.
- **`MutexLru`** — strategy 1: one global mutex around `LruCore`. Simple,
  exact, the baseline.
- **`ShardedLru`** — strategy 2: N independently-locked shards, each its own
  `LruCore`. Trades a single global LRU for parallelism.

Header-only library under `include/lru/`. No third-party dependencies — only
the C++17 standard library. The build is a plain `Makefile` (see
[Assumptions](#assumptions) for why, given there's no CMake).

---

## Build & run (exact commands)

Everything needs only `make` and a C++17 compiler (`clang++` or `g++`).
Override the compiler with `make CXX=g++`.

```sh
make test     # build + run the full test suite (single-threaded + concurrent)
make tsan     # build + run tests under ThreadSanitizer + UBSan   <-- the gate
make asan     # build + run tests under AddressSanitizer + UBSan
make ubsan    # build + run tests under UBSan only (optimized)
make fuzz     # build + run the differential fuzzer (ASan+UBSan, ~300k cases)
make bench    # build + run the throughput benchmark (~12s, prints tables)
make clean
```

A clean clone builds and runs with just `make test`. Nothing to install.

### Coverage-guided fuzzing (optional)

`make fuzz` uses a portable, self-contained driver that works with any
compiler. For *coverage-guided* fuzzing you need an LLVM clang with libFuzzer
(Apple clang does **not** ship it):

```sh
brew install llvm
make fuzz-libfuzzer CXX=/opt/homebrew/opt/llvm/bin/clang++   # 60s by default
```

Both modes run the **same** harness (`fuzz/fuzz_lru.cpp`); only the input
source differs.

---

## Interface & design decisions

```cpp
// Capacity (and, for the sharded variant, shard count) is a compile-time
// template parameter — see "Synchronization strategies" for why, and the
// tradeoff that buys.
template <class K, class V, size_t Capacity>                   class MutexLru;
template <class K, class V, size_t Capacity, size_t Shards=16> class ShardedLru;

// Both expose the same interface:
  std::optional<V> get(const K&);    // hit -> value (and marks MRU); miss -> nullopt
  void             put(const K&, V); // insert or update; marks MRU; may evict
  bool             erase(const K&);  // true if removed
  std::optional<V> peek(const K&) const;        // read without touching recency
  size_t           size() const;
  static constexpr size_t capacity();
```

I returned `std::optional<V>` (a value copy) rather than a pointer/reference.
With concurrency a reference into the cache is unsafe — another thread can evict
the node out from under you — so the safe, ergonomic contract is "get gives you
your own copy." `peek` exists for tests/metrics that must check presence without
perturbing recency.

The two judgment calls the prompt flags, and how I decided:

1. **Does `put` on an existing key count as a use?** **Yes** — it updates the
   value *and* moves the key to most-recently-used. Writing a key is at least as
   strong a signal of relevance as reading it; treating a fresh write as "cold"
   would let a just-written entry be evicted immediately, which is surprising.
   (Single-threaded test: `test_put_update_refreshes_recency`.)

2. **Does a missing lookup have side effects?** **No.** A `get` miss returns
   `nullopt` and changes nothing — no insertion, no recency change. Inserting on
   miss would make `get` a mutating "get-or-default," a different contract that
   surprises callers and would let reads evict live entries.
   (Test: `test_miss_has_no_side_effects`.)

Other calls: `capacity` must be `>= 1` (constructing with 0 throws
`std::invalid_argument` — a zero-capacity cache is a bug, not a no-op cache).
Eviction has no tiebreak ambiguity: recency is a total order maintained by the
list, so the victim is always the single tail node.

---

## Synchronization strategies

**`MutexLru` (baseline).** One `std::mutex`; every operation takes it. Note that
**`get` takes the *write* path**, not a read path — in an LRU a hit reorders the
recency list, so `get` mutates shared state. This is exactly why a
reader-writer lock is the wrong tool here: there are essentially no read-only
operations to run concurrently (`peek` aside), so an `RWLock` would pay for
shared/exclusive bookkeeping while almost always taking the exclusive path. I
did not use one.

**`ShardedLru` (the deliberate one).** The keyspace is partitioned into N shards
(default 16), each an independent `LruCore` + mutex. A key is routed by
`std::hash(key) % N`, so operations on different shards proceed in parallel and
contention drops ~1/N.

*Routing — fast, with a documented caveat.* N is a **compile-time** constant
(template parameter), so `std::hash(key) % N` strength-reduces to cheap bit ops —
for `% 16` it's a single bitwise AND (verified in the assembly: `and x0, x0,
#0xf`, no divide). The caveat: I route with a bare `std::hash % N` and no extra
bit-mixing. For **string/byte** keys `std::hash` is a real hash, so this is fine.
For **integer** keys `std::hash` is the identity, so `% 16` is literally the low
4 bits of the key — integer keys strided by a multiple of 16 (e.g. power-of-two-
aligned ids) would pile onto one shard. The workloads here use random/sequential
keys, which spread fine; if aligned integer keys were a concern the fix is a
**prime** N (coprime to common strides) or an avalanche mix before the modulo,
neither of which changes the rest of the design. I chose the simple, fast version
and documented the failure mode rather than hide it.

*The tradeoffs, stated so they're deliberate, not accidental:*

- **Capacity is baked into the type.** It can't be set at runtime (no sizing from
  a config or memory budget), and `ShardedLru<…,1000>` and `ShardedLru<…,2000>`
  are distinct types. For a general cache that's a real ergonomic cost; the
  payoff is the strength-reduced modulo from a compile-time-constant N. (If
  runtime sizing mattered more, I'd make capacity a constructor argument — it
  contributes nothing to the routing-speed win; only the shard count being
  constant does.)
- **Recency is per shard**, so eviction is N independent LRUs, not one global
  LRU. The victim on insert is the LRU *of that shard*, which can be more
  recently used than some entry in another shard.
- **Capacity is partitioned up front**, so a skewed workload can make a hot shard
  evict while a cold shard sits half-empty. (Visible in tests: a sharded cache of
  capacity 1024 settles a little below 1024 live entries under a random load,
  because keys don't divide perfectly across the 16 shards.)

For a cache the per-shard tradeoff is usually acceptable — approximate global LRU
in exchange for real parallelism — but it *is* a correctness-relevant behavior
change, not a free win, which is why it's spelled out here and in the tests.

---

## Verification

> Sanitizer and fuzzer output is reproducible with the commands above. A
> captured TSan run is in [`docs/tsan_output.txt`](docs/tsan_output.txt).

**Single-threaded correctness** (`make test`, the `== single-threaded ==`
group): basic hit/miss, exact LRU eviction, the two judgment-call decisions
above, erase, capacity validation, and an exact ordered eviction sequence.

**Concurrency, run against *both* strategies:**

- *Value integrity + capacity bound.* 8 threads, 200k ops each, over a 4096-key
  space (heavy overlap). Every writer of key `k` writes the same `mix(k)`, so any
  `get` returning something else means a torn read/write — asserted to be zero.
  `size() <= capacity()` is checked throughout. This is what TSan watches.
- *Eviction order under load* (`concurrent_eviction_order`). This is the test
  that **fails if recency handling is wrong under concurrency**, not just a
  single-threaded sanity check. A small hot set is `get`-touched by every thread
  on every round while a flood of unique cold keys is inserted (24,000 cold
  inserts vs. capacity 2,000). A correct LRU can only evict a hot key if
  `capacity` distinct other keys are touched between two of its accesses — which
  never happens, so **every hot key must survive**. Break recency (e.g. `get`
  stops refreshing, or eviction takes the MRU) and the cold flood evicts the hot
  set and the final assertion fails.

**Sanitizers.** `make tsan` (ThreadSanitizer + UBSan) is the concurrency gate;
`make asan` and `make ubsan` add memory + UB coverage. All clean. UBSan is built
with `-fno-sanitize-recover`, so any violation aborts the run rather than
printing and continuing.

**Differential fuzzing** (`make fuzz`). The fuzzer decodes a byte stream into a
sequence of `get`/`put`/`erase` ops and runs them against both `LruCore` and a
**separately implemented, deliberately naive vector-based oracle**, asserting
they agree on every return value, the full resident set, every value, and size
after *every* op. This fuzzes the eviction/recency *logic* the concurrent
wrappers reuse. (Concurrency races are covered by the TSan stress tests above —
libFuzzer is single-threaded.)

I confirmed the fuzzer actually catches bugs (a negative control): flipping
eviction to drop the MRU instead of the LRU makes it abort within milliseconds
with `FUZZ MISMATCH: resident set / value diverged` and a hex dump of the
reproducing input. A test harness that can't fail isn't evidence.

---

## Writeup

### Q1 — Which strategy, and why?

**Use `ShardedLru` for any real concurrent use.** It's the only one that doesn't
serialize every operation, and the benchmark confirms it wins at the thread
counts where threads actually fight for the lock (~2x at 4 threads). By 16
threads the machine runs out of memory bandwidth and cores, so the two converge.
The single mutex stays in the repo as the correctness reference and because it's
genuinely the right choice when contention is low — it's faster when uncontended
and gives an exact global LRU.

### Q2 — What is the actual bottleneck, and how do I know (rather than guess)?

**It is not lock contention.** Two pieces of evidence:

1. The small cache (fits in CPU cache) is faster than the large one in every
   benchmark cell. So a big chunk of the time is just waiting on memory, because
   each operation chases pointers through the linked list and hash map, and a
   large working set doesn't fit in cache.
2. With 16 shards and 4 threads, the threads almost never land on the same shard,
   so there's basically no lock contention left — and it still doesn't scale up.
   If locks were the problem, removing the contention would have helped. It
   didn't, so what's left is memory bandwidth and the laptop's CPU itself.

That last part needs a word of explanation. This laptop has two kinds of CPU
cores — a few fast "performance" cores and several slower "efficiency" cores
(the usual phone/laptop design). It also speeds up a single busy core when the
others are idle. So one thread runs on a fast core at a high clock; adding more
threads spreads work onto slower cores at a lower clock. The per-thread speed
drops for reasons that have nothing to do with my code or the locks.

One more measured fact: single-threaded, the sharded path is ~1.4x slower than
the mutex path (the 0.69–0.75x rows in the benchmark). That's its fixed per-op
cost — hashing the key and taking the modulo to pick a shard, plus splitting one
map into N smaller ones. Sharding only pays off once mutex contention costs more
than that overhead, which here happens around 4 threads.

### Q3 — Something I tried that didn't work

I rewrote the shard routing three ways — a MurmurHash3 `fmix64` mix, then
`std::hash % prime`, then a plain `std::hash % 16` (which the compiler turns into
a single AND instruction, confirmed in the assembly). On this machine all three
benchmark the same, because routing isn't the bottleneck — the loop is waiting on
memory, not on the divide. So the "optimizations" changed nothing, and I kept the
simplest fast one, documenting its one real caveat (a non-prime modulus over
integer keys is weak for keys spaced a power of two apart).

> **Note on the hash choice.** The MurmurHash `fmix64` avalanche mix is probably
> the more evenly-distributed option — it scrambles all the bits before the
> modulo, so even adversarial/strided integer keys spread across shards. I didn't
> fully understand the mix well enough to be confident reasoning about it, so for
> the explanation above I leaned on the `% big prime` version instead: a prime
> modulus is coprime to common power-of-two strides, so it's the distribution
> argument I can actually justify. Since all three measured identically here, the
> choice is about which one I can explain, not about speed.

Same story for how the shards are stored: I switched from `unique_ptr<Shard>` to
a contiguous `deque<Shard>` expecting a single-thread win and got none; I kept
the `deque` only because the code is cleaner. Each time I had a theory about
where the time went, measured it, and was wrong — routing and indirection just
aren't it.

### Q4 — What breaks first if you try to scale across machines?

**Shared memory.** Both strategies assume every thread sees the same memory;
across machines there is no shared hash map and no mutex to take. The recency
tracking is the hard part: every `get` is a write (it moves a key to
most-recently-used), so you can't treat reads as cheap or freely replicated.
You'd either keep recency in one central place (which recreates the single-mutex
bottleneck, now as a network hop) or, more realistically, give up exact global
LRU and let each node evict on its own, approximately — the sharding tradeoff
again, one level up — routing keys to nodes with something like consistent
hashing.

---

## Assumptions

- **Build system: plain `Makefile`, not CMake.** The prompt says assume nothing
  beyond a standard toolchain; `make` + a C++17 compiler is the lowest common
  denominator and needs nothing installed. (My own machine doesn't even have
  CMake.) The whole library is header-only, so the build is trivial.
- **Fuzzing is portable by default.** Apple clang lacks libFuzzer, so the default
  `make fuzz` is a self-contained seeded driver that runs everywhere; libFuzzer
  is an opt-in target for those who have an LLVM clang.
- **No lock-free implementation**, by design. The prompt says it's not required
  and warns a hidden bug there scores worse than a clean locked solution; I spent
  the time on verification instead.
- **Capacity (and shard count) is a compile-time template parameter**, not a
  runtime argument. This is a deliberate, debatable call: making the shard count
  a constant lets `std::hash % N` strength-reduce to a single AND, at the cost of
  runtime sizing (you can't pick the capacity from a config file, and different
  capacities are different types). For a library meant for broad reuse I'd more
  likely keep capacity a constructor argument — the routing-speed win comes from
  the *shard count* being constant, not the capacity — but the brief was to push
  it to compile time, so it is.
- `K` must be hashable (`std::hash<K>`) and equality-comparable; `V` copyable.

## Repository layout

```
include/lru/lru_core.hpp     single-threaded exact LRU (the data structure)
include/lru/mutex_lru.hpp    strategy 1: single global mutex
include/lru/sharded_lru.hpp  strategy 2: sharded, independently-locked
tests/test_main.cpp          single-threaded + concurrent tests (no deps)
fuzz/fuzz_lru.cpp            differential fuzzer (portable + libFuzzer modes)
bench/bench.cpp              throughput benchmark
docs/tsan_output.txt         captured ThreadSanitizer run
Makefile
```
# Concurrent-LRU
# LRU
