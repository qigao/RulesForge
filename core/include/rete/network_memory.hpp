#ifndef NETWORK_MEMORY_HPP
#define NETWORK_MEMORY_HPP

#include "model/token.hpp"
#include "execution/rfl_accumulators.hpp"
#include "rete/compiler/rete_mir_plan.hpp"
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rulesforge {

// Compact open-addressing flat hash map for integer/pointer keys.
// Zero per-entry heap allocations; backward-shift deletion avoids tombstones.
template <typename K, typename V>
class FlatHashMap {
  static_assert(std::is_integral_v<K> || std::is_pointer_v<K>,
                "FlatHashMap supports integral and pointer keys");

  struct Slot {
    std::pair<K, V> kv{};
    uint8_t occupied = 0;
  };

public:
  template <bool IsConst>
  class Iterator {
  public:
    using SlotPtr = std::conditional_t<IsConst, Slot const *, Slot *>;
    using ValueRef = std::conditional_t<IsConst, std::pair<K, V> const &, std::pair<K, V> &>;
    using ValuePtr = std::conditional_t<IsConst, std::pair<K, V> const *, std::pair<K, V> *>;

    Iterator() = default;
    Iterator(SlotPtr ptr, SlotPtr end) : ptr_(ptr), end_(end) { advance(); }

    ValueRef operator*() const { return ptr_->kv; }
    ValuePtr operator->() const { return &ptr_->kv; }

    Iterator &operator++() {
      ++ptr_;
      advance();
      return *this;
    }

    bool operator==(Iterator const &other) const { return ptr_ == other.ptr_; }
    bool operator!=(Iterator const &other) const { return ptr_ != other.ptr_; }

  private:
    friend class FlatHashMap;
    void advance() {
      while (ptr_ < end_ && !ptr_->occupied) {
        ++ptr_;
      }
    }
    SlotPtr ptr_ = nullptr;
    SlotPtr end_ = nullptr;
  };

  using iterator = Iterator<false>;
  using const_iterator = Iterator<true>;

  FlatHashMap() = default;

  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

  void clear() {
    slots_.clear();
    size_ = 0;
  }

  void reserve(std::size_t expected) {
    if (expected == 0) return;
    std::size_t needed = (expected * 10 + 6) / 7;
    if (needed < 8) needed = 8;
    std::size_t cap = 8;
    while (cap < needed) cap <<= 1;
    if (cap > slots_.size()) {
      rehash(cap);
    }
  }

  iterator begin() { return iterator(slots_.data(), slots_.data() + slots_.size()); }
  iterator end() { return iterator(slots_.data() + slots_.size(), slots_.data() + slots_.size()); }
  const_iterator begin() const { return const_iterator(slots_.data(), slots_.data() + slots_.size()); }
  const_iterator end() const { return const_iterator(slots_.data() + slots_.size(), slots_.data() + slots_.size()); }

  iterator find(K key) {
    if (size_ == 0) return end();
    std::size_t const mask = slots_.size() - 1;
    std::size_t idx = hash_key(key) & mask;
    while (slots_[idx].occupied) {
      if (slots_[idx].kv.first == key) {
        return iterator(slots_.data() + idx, slots_.data() + slots_.size());
      }
      idx = (idx + 1) & mask;
    }
    return end();
  }

  const_iterator find(K key) const {
    if (size_ == 0) return end();
    std::size_t const mask = slots_.size() - 1;
    std::size_t idx = hash_key(key) & mask;
    while (slots_[idx].occupied) {
      if (slots_[idx].kv.first == key) {
        return const_iterator(slots_.data() + idx, slots_.data() + slots_.size());
      }
      idx = (idx + 1) & mask;
    }
    return end();
  }

  std::size_t count(K key) const { return find(key) != end() ? 1 : 0; }

  template <typename... Args>
  std::pair<iterator, bool> try_emplace(K key, Args &&...args) {
    ensure_capacity_for_one();
    std::size_t const mask = slots_.size() - 1;
    std::size_t idx = hash_key(key) & mask;
    while (slots_[idx].occupied) {
      if (slots_[idx].kv.first == key) {
        return {iterator(slots_.data() + idx, slots_.data() + slots_.size()), false};
      }
      idx = (idx + 1) & mask;
    }
    slots_[idx].kv.first = key;
    slots_[idx].kv.second = V(std::forward<Args>(args)...);
    slots_[idx].occupied = 1;
    ++size_;
    return {iterator(slots_.data() + idx, slots_.data() + slots_.size()), true};
  }

  template <typename U>
  std::pair<iterator, bool> emplace(K key, U &&val) {
    return try_emplace(key, std::forward<U>(val));
  }

  V &operator[](K key) {
    return try_emplace(key).first->second;
  }

  std::size_t erase(K key) {
    if (size_ == 0) return 0;
    std::size_t const mask = slots_.size() - 1;
    std::size_t idx = hash_key(key) & mask;
    while (slots_[idx].occupied) {
      if (slots_[idx].kv.first == key) {
        erase_at(idx);
        return 1;
      }
      idx = (idx + 1) & mask;
    }
    return 0;
  }

  void erase(iterator it) {
    if (it == end()) return;
    erase_at(static_cast<std::size_t>(it.ptr_ - slots_.data()));
  }

private:
  static std::size_t hash_key(K key) noexcept {
    uint64_t x = 0;
    if constexpr (std::is_pointer_v<K>) {
      x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(key));
      x >>= 3;
    } else {
      x = static_cast<uint64_t>(key);
    }
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return static_cast<std::size_t>(x);
  }

  void ensure_capacity_for_one() {
    if (slots_.empty()) {
      rehash(8);
    } else if ((size_ + 1) * 10 >= slots_.size() * 7) {
      rehash(slots_.size() * 2);
    }
  }

  void rehash(std::size_t new_cap) {
    std::vector<Slot> old = std::move(slots_);
    slots_.clear();
    slots_.resize(new_cap);
    std::size_t const mask = new_cap - 1;
    for (auto &slot : old) {
      if (!slot.occupied) continue;
      std::size_t idx = hash_key(slot.kv.first) & mask;
      while (slots_[idx].occupied) {
        idx = (idx + 1) & mask;
      }
      slots_[idx].kv = std::move(slot.kv);
      slots_[idx].occupied = 1;
    }
  }

  void erase_at(std::size_t pos) {
    std::size_t const mask = slots_.size() - 1;
    std::size_t cur = pos;
    std::size_t next = (cur + 1) & mask;
    while (slots_[next].occupied) {
      std::size_t const home = hash_key(slots_[next].kv.first) & mask;
      if (((cur - home) & mask) < ((next - home) & mask)) {
        slots_[cur].kv = std::move(slots_[next].kv);
        cur = next;
      }
      next = (next + 1) & mask;
    }
    slots_[cur].occupied = 0;
    slots_[cur].kv = std::pair<K, V>{};
    --size_;
  }

  std::vector<Slot> slots_;
  std::size_t size_ = 0;
};

// Inline-optimized set of int64_t fact IDs: zero heap allocation for 0 or 1 element.
class SmallFactIdSet {
public:
  std::size_t size() const noexcept {
    return overflow_ ? overflow_->size() : static_cast<std::size_t>(inline_count_);
  }
  bool empty() const noexcept { return size() == 0; }

  void insert(int64_t id) {
    if (overflow_) {
      overflow_->insert(id);
      return;
    }
    if (inline_count_ == 0) {
      single_id_ = id;
      inline_count_ = 1;
      return;
    }
    if (single_id_ == id) {
      return;
    }
    overflow_ = std::make_unique<std::unordered_set<int64_t>>();
    overflow_->reserve(4);
    overflow_->insert(single_id_);
    overflow_->insert(id);
    inline_count_ = 0;
  }

  void erase(int64_t id) {
    if (overflow_) {
      overflow_->erase(id);
      return;
    }
    if (inline_count_ == 1 && single_id_ == id) {
      inline_count_ = 0;
    }
  }

private:
  int64_t single_id_ = 0;
  uint8_t inline_count_ = 0;
  std::unique_ptr<std::unordered_set<int64_t>> overflow_;
};

// Inline-optimized pointer bucket: zero heap allocation for 0 or 1 element.
template <typename T>
class SmallPtrList {
  static_assert(std::is_pointer_v<T>);

public:
  bool empty() const noexcept { return count_ == 0 && !overflow_; }

  void push_back(T ptr) {
    if (overflow_) {
      overflow_->push_back(ptr);
      return;
    }
    if (count_ == 0) {
      first_ = ptr;
      count_ = 1;
      return;
    }
    overflow_ = std::make_unique<std::vector<T>>();
    overflow_->reserve(4);
    overflow_->push_back(first_);
    overflow_->push_back(ptr);
    first_ = nullptr;
    count_ = 0;
  }

  void remove(T ptr) {
    if (overflow_) {
      auto it = std::find(overflow_->begin(), overflow_->end(), ptr);
      if (it != overflow_->end()) {
        *it = overflow_->back();
        overflow_->pop_back();
      }
      if (overflow_->empty()) {
        overflow_.reset();
      }
      return;
    }
    if (count_ == 1 && first_ == ptr) {
      first_ = nullptr;
      count_ = 0;
    }
  }

  template <typename Fn>
  void for_each(Fn &&fn) const {
    if (overflow_) {
      for (T p : *overflow_) {
        fn(p);
      }
      return;
    }
    if (count_ == 1) {
      fn(first_);
    }
  }

private:
  T first_ = nullptr;
  uint8_t count_ = 0;
  std::unique_ptr<std::vector<T>> overflow_;
};

} // namespace rulesforge

struct MemSlotCounts {
  int alpha = 0;
  int hashed_join = 0;
  int cross_product_join = 0;
  int beta_condition = 0;
  int accumulate = 0;
  int terminal = 0;
  int query_terminal = 0;
  int query_call = 0;
  int eval = 0;
  int unnest = 0;
  int window = 0;
};

struct NetworkMemory {
  // --- AlphaExit state (dense flat bitset per exit, zero per-fact malloc) ---
  using AlphaMem = rulesforge::FlatFactBitset;

  // --- Per-session bump-allocated flat fact slots ---
  rulesforge::FactSlotStore fact_slots;

  // --- HashedJoinNode state ---
  struct HashedJoinMem {
    // Fast native-key Int64 equijoin index (zero heap nodes / zero ConstraintValue copies).
    rulesforge::FlatHashMap<int64_t, rulesforge::SmallPtrList<TokenWME const *>> left_i64;
    rulesforge::FlatHashMap<int64_t, rulesforge::SmallPtrList<Fact *>> right_i64;
    rulesforge::FlatHashMap<TokenWME const *, int64_t> left_i64_keys;
    rulesforge::FlatHashMap<int64_t, int64_t> right_i64_keys;

    // General ConstraintValue fallback index (String / Double / Enum / composite keys).
    std::unordered_map<ConstraintValue, std::vector<TokenWME const *>, ConstraintValueHasher,
                       ConstraintValueEquals>
        left;
    std::unordered_map<ConstraintValue, std::vector<Fact *>, ConstraintValueHasher,
                       ConstraintValueEquals>
        right;
    // Keys are the values admitted to the indexes, not live Fact fields.
    // MODIFY changes the fact before propagation, and RETRACT can arrive
    // through a changed upstream WME. Both sides must remove the old key.
    std::unordered_map<TokenWME const *, ConstraintValue> left_keys;
    std::unordered_map<int64_t, ConstraintValue> right_keys;
    std::unordered_map<TokenWME const *, std::vector<TokenWME const *>> left_to_children;
  };

  // --- CrossProductJoinNode state ---
  struct CrossProductJoinMem {
    rulesforge::FlatHashMap<TokenWME const *, TokenWME const *> left;
    rulesforge::FlatHashMap<int64_t, Fact *> right;
    std::unordered_map<TokenWME const *, std::vector<TokenWME const *>> left_to_children;
  };

  // --- BetaConditionNode (Not/Exists) state ---
  struct BetaConditionMem {
    struct LeftMemoryItem {
      TokenWME const *wme = nullptr;
      rulesforge::SmallFactIdSet matched_fact_ids;
    };
    rulesforge::FlatHashMap<TokenWME const *, LeftMemoryItem> left;
    rulesforge::FlatHashMap<int64_t, Fact *> right;

    // Fast Int64 equijoin index (zero ConstraintValue copy / zero vector malloc per unique key).
    rulesforge::FlatHashMap<int64_t, rulesforge::SmallPtrList<TokenWME const *>> left_i64_index;
    rulesforge::FlatHashMap<int64_t, rulesforge::SmallPtrList<Fact *>> right_i64_index;
    rulesforge::FlatHashMap<TokenWME const *, int64_t> left_i64_keys;
    rulesforge::FlatHashMap<int64_t, int64_t> right_i64_keys;

    // General ConstraintValue hash index (for String / Double / UInt64 / composite keys).
    std::unordered_map<ConstraintValue, std::vector<TokenWME const *>, ConstraintValueHasher,
                       ConstraintValueEquals>
        left_index;
    std::unordered_map<ConstraintValue, std::vector<Fact *>, ConstraintValueHasher,
                       ConstraintValueEquals>
        right_index;
    std::unordered_map<TokenWME const *, ConstraintValue> left_keys;
    std::unordered_map<int64_t, ConstraintValue> right_keys;
    std::vector<TokenWME const *> left_unindexed;
    std::vector<Fact *> right_unindexed;
  };

  // --- AccumulateNode state ---
  struct AccumulateMem {
    struct LeftMemoryItem {
      TokenWME const *wme;
      Fact *result_fact = nullptr;
      TokenWME const* result_wme = nullptr;
      bool temporary_result = false;
      std::unique_ptr<IAccumulator> accumulator;
      std::vector<Fact *> contributing_facts_list;

      LeftMemoryItem() = default;
      LeftMemoryItem(LeftMemoryItem &&) noexcept = default;
      LeftMemoryItem &operator=(LeftMemoryItem &&) noexcept = default;
      LeftMemoryItem(LeftMemoryItem const &) = delete;
      LeftMemoryItem &operator=(LeftMemoryItem const &) = delete;
    };
    struct Group {
      LeftMemoryItem item;
      std::deque<std::pair<int64_t, ConstraintValue>> members;
    };
    std::map<std::vector<std::string>, Group> groups;
    std::unordered_map<TokenWME const *, LeftMemoryItem> left;
    std::unordered_map<int64_t, Fact *> right;

    AccumulateMem() = default;
    AccumulateMem(AccumulateMem &&) noexcept = default;
    AccumulateMem &operator=(AccumulateMem &&) noexcept = default;
    AccumulateMem(AccumulateMem const &) = delete;
    AccumulateMem &operator=(AccumulateMem const &) = delete;
  };

  // --- TerminalNode state ---
  struct TerminalMem {
    struct DirectEntry {
      size_t activation_id = 0;
      TokenWME const *wme = nullptr;
    };
    // The token owns one session-issued identity until its RETRACT.
    rulesforge::FlatHashMap<TokenWME const *, size_t> memory;
    // Direct single-pattern AlphaExit -> TerminalNode bypass (keyed by fact->id, O(1) retract).
    rulesforge::FlatHashMap<int64_t, DirectEntry> direct_memory;
  };

  // --- QueryTerminalNode state ---
  struct QueryTerminalMem {
    std::map<TokenWME const *, Token> results;
  };

  // --- QueryCallNode state ---
  struct QueryCallMem {
    struct Row {
      std::vector<QueryValue> values;
      std::vector<std::unique_ptr<Fact>> scalars;
      TokenWME const* token = nullptr;
    };
    struct Match {
      Token parent;
      std::vector<Row> rows;
    };
    std::unordered_map<TokenWME const*, Match> left;
  };

  // --- EvalNode state ---
  struct EvalMem {
    std::unordered_map<TokenWME const *, TokenWME const *> memory;
  };

  // --- UnnestNode state ---
  struct UnnestMem {
    std::unordered_map<TokenWME const *, std::pair<TokenWME const *, std::vector<TokenWME const *>>>
        parent_to_children;
  };

  // --- WindowNode state ---
  struct WindowMem {
    struct Entry {
      Fact* fact;
      std::int64_t timestamp;
      bool visible;
    };
    std::vector<Entry> entries;
  };

  // Flat arrays — one entry per node of that kind, indexed by mem_slot
  std::vector<AlphaMem> alpha;
  std::vector<HashedJoinMem> hashed_join;
  std::vector<CrossProductJoinMem> cross_product_join;
  std::vector<BetaConditionMem> beta_condition;
  std::vector<AccumulateMem> accumulate;
  std::vector<TerminalMem> terminal;
  std::vector<QueryTerminalMem> query_terminal;
  std::vector<QueryCallMem> query_call;
  std::vector<EvalMem> eval;
  std::vector<UnnestMem> unnest;
  std::vector<WindowMem> window;

  void allocate(MemSlotCounts const &counts) {
    alpha.resize(counts.alpha);
    hashed_join.resize(counts.hashed_join);
    cross_product_join.resize(counts.cross_product_join);
    beta_condition.resize(counts.beta_condition);
    accumulate.resize(counts.accumulate);
    terminal.resize(counts.terminal);
    query_terminal.resize(counts.query_terminal);
    query_call.resize(counts.query_call);
    eval.resize(counts.eval);
    unnest.resize(counts.unnest);
    window.resize(counts.window);
  }
};

#endif // NETWORK_MEMORY_HPP
