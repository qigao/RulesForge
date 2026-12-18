#ifndef WORKING_MEMORY_HPP
#define WORKING_MEMORY_HPP

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/fact.hpp"

class WorkingMemory {
public:
  Fact *insert(Fact *fact) {
    if (!fact)
      return nullptr;
    assign_id(*fact);
    int64_t const id = fact->id;
    if (id > 0 && static_cast<uint64_t>(id) < kDenseLimit) {
      auto const idx = static_cast<std::size_t>(id);
      if (idx >= dense_facts_.size()) {
        std::size_t next = dense_facts_.empty() ? 64 : dense_facts_.size();
        while (next <= idx) {
          next *= 2;
        }
        if (next > kDenseLimit) {
          next = kDenseLimit;
        }
        dense_facts_.resize(next, nullptr);
      }
      if (dense_facts_[idx] == nullptr) {
        ++count_;
      }
      dense_facts_[idx] = fact;
      return fact;
    }
    auto [it, inserted] = overflow_facts_.insert_or_assign(id, fact);
    if (inserted) {
      ++count_;
    }
    return fact;
  }

  void insert_batch(std::vector<Fact *> const &facts) {
    reserve_for_additional(facts.size());
    for (auto *fact : facts) {
      insert(fact);
    }
  }

  void remove(int64_t fact_id) {
    if (fact_id > 0 && static_cast<uint64_t>(fact_id) < dense_facts_.size()) {
      auto const idx = static_cast<std::size_t>(fact_id);
      if (dense_facts_[idx] != nullptr) {
        dense_facts_[idx] = nullptr;
        --count_;
      }
      return;
    }
    if (overflow_facts_.erase(fact_id) > 0) {
      --count_;
    }
  }

  Fact *get(int64_t fact_id) const {
    if (fact_id > 0 && static_cast<uint64_t>(fact_id) < dense_facts_.size()) {
      return dense_facts_[static_cast<std::size_t>(fact_id)];
    }
    auto it = overflow_facts_.find(fact_id);
    return (it != overflow_facts_.end()) ? it->second : nullptr;
  }

  bool contains(int64_t fact_id) const { return get(fact_id) != nullptr; }

  bool contains_fact_pointer(Fact const *fact) const {
    if (fact == nullptr) {
      return false;
    }
    if (fact->id > 0) {
      if (get(fact->id) == fact) {
        return true;
      }
    }
    std::unordered_set<Fact const *> visited;
    for (Fact *root : dense_facts_) {
      if (root && contains_nested_fact(root, fact, visited)) {
        return true;
      }
    }
    for (auto const &[id, root] : overflow_facts_) {
      (void)id;
      if (contains_nested_fact(root, fact, visited)) {
        return true;
      }
    }
    return false;
  }

  std::size_t count() const { return count_; }

  std::vector<Fact *> snapshot() const {
    std::vector<Fact *> result;
    result.reserve(count_);
    for (Fact *fact : dense_facts_) {
      if (fact) {
        result.push_back(fact);
      }
    }
    for (auto const &[id, fact] : overflow_facts_) {
      (void)id;
      result.push_back(fact);
    }
    return result;
  }

  template <class Fn>
  void for_each_since(int64_t first_id, Fn &&fn) const {
    if (first_id < 1) {
      first_id = 1;
    }
    if (first_id >= next_id_) {
      return;
    }
    for (int64_t id = first_id; id < next_id_; ++id) {
      if (Fact *fact = get(id)) {
        fn(fact);
      }
    }
  }

  void clear(bool reset_next_id = true) {
    dense_facts_.clear();
    overflow_facts_.clear();
    count_ = 0;
    if (reset_next_id) {
      next_id_ = 1;
    }
  }

  void reserve_for_additional(std::size_t additional) {
    uint64_t const needed = static_cast<uint64_t>(next_id_) + additional + 1;
    if (needed < kDenseLimit && needed > dense_facts_.size()) {
      dense_facts_.reserve(static_cast<std::size_t>(needed));
    }
  }

  int64_t reserve_next_id() { return next_id_++; }

  int64_t next_id() const { return next_id_; }

  void assign_nested_ids(Fact &fact) {
    assign_id(fact);
    for (auto &[key, val] : fact.fields) {
      (void)key;
      if (std::holds_alternative<FactList>(val)) {
        for (auto *nested_fact : std::get<FactList>(val).facts) {
          if (nested_fact) {
            assign_nested_ids(*nested_fact);
          }
        }
      }
    }
  }

private:
  static constexpr std::size_t kDenseLimit = 1u << 20;

  static bool contains_nested_fact(Fact const *current, Fact const *needle,
                                   std::unordered_set<Fact const *> &visited) {
    if (current == nullptr || needle == nullptr) {
      return false;
    }
    if (current == needle) {
      return true;
    }
    if (!visited.insert(current).second) {
      return false;
    }
    for (auto const &[key, value] : current->fields) {
      (void)key;
      if (!std::holds_alternative<FactList>(value)) {
        continue;
      }
      for (auto const *nested : std::get<FactList>(value).facts) {
        if (contains_nested_fact(nested, needle, visited)) {
          return true;
        }
      }
    }
    return false;
  }

  void assign_id(Fact &fact) {
    if (fact.id == 0) {
      fact.id = next_id_++;
    } else if (fact.id >= next_id_) {
      next_id_ = fact.id + 1;
    }
  }

  int64_t next_id_ = 1;
  std::size_t count_ = 0;
  std::vector<Fact *> dense_facts_;
  std::unordered_map<int64_t, Fact *> overflow_facts_;
};

#endif // WORKING_MEMORY_HPP
