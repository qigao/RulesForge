#ifndef AGENDA_HPP
#define AGENDA_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "model/parsed_rule.hpp"
#include "model/token.hpp"

class Agenda {
public:
  struct DelayedActivation {
    std::chrono::steady_clock::time_point fire_time;
    Activation activation;
    bool operator>(DelayedActivation const &other) const { return fire_time > other.fire_time; }
  };

  void add(Activation const &activation) {
    size_t const h = activation.hash_value;
    if (h < kDenseLimit) {
      if (h >= dense_slots_.size()) {
        size_t next = dense_slots_.empty() ? 64 : dense_slots_.size();
        while (next <= h) {
          next *= 2;
        }
        if (next > kDenseLimit) {
          next = kDenseLimit;
        }
        dense_slots_.resize(next);
      }
      auto &slot = dense_slots_[h];
      if (!slot.alive) {
        slot.alive = true;
        ++active_count_;
        if (activation.rule && activation.rule->lock_on_active) {
          ++lock_on_active_count_;
        }
      } else {
        bool const old_lock = slot.activation.rule && slot.activation.rule->lock_on_active;
        bool const new_lock = activation.rule && activation.rule->lock_on_active;
        if (old_lock && !new_lock) --lock_on_active_count_;
        else if (!old_lock && new_lock) ++lock_on_active_count_;
      }
      slot.activation = activation;
    } else {
      auto [it, inserted] = overflow_map_.insert_or_assign(h, activation);
      if (inserted) {
        ++active_count_;
        if (activation.rule && activation.rule->lock_on_active) {
          ++lock_on_active_count_;
        }
      } else {
        recompute_lock_on_active_count();
      }
    }

    int const sal = activation.rule->salience;
    if (fast_mode_) {
      if (fast_stack_.empty()) {
        fast_salience_ = sal;
        fast_stack_.push_back(h);
      } else if (sal == fast_salience_ && h > fast_stack_.back()) {
        fast_stack_.push_back(h);
      } else {
        promote_to_heap();
        agenda_queue_.push({sal, h});
      }
    } else {
      agenda_queue_.push({sal, h});
    }

    if (activation.rule->activation_group) {
      activation_group_map_[*activation.rule->activation_group].insert(h);
    }
  }

  void add_with_duration(Activation const &activation) {
    if (activation.rule->duration > 0) {
      auto fire_time =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(activation.rule->duration);
      delayed_activations_.push({fire_time, activation});
      return;
    }
    add(activation);
  }

  void add_batch(std::vector<Activation> const &activations) {
    if (fast_mode_) {
      fast_stack_.reserve(fast_stack_.size() + activations.size());
    }
    for (auto const &activation : activations) {
      add(activation);
    }
  }

  void flush_ready_delayed() {
    if (delayed_activations_.empty()) {
      return;
    }
    auto now = std::chrono::steady_clock::now();
    while (!delayed_activations_.empty() && delayed_activations_.top().fire_time <= now) {
      auto delayed = delayed_activations_.top();
      delayed_activations_.pop();
      add(delayed.activation);
    }
  }

  bool remove(size_t activation_hash) {
    if (activation_hash < dense_slots_.size()) {
      auto &slot = dense_slots_[activation_hash];
      if (!slot.alive) {
        return false;
      }
      if (slot.activation.rule->activation_group) {
        remove_from_activation_group(*slot.activation.rule->activation_group, activation_hash);
      }
      if (slot.activation.rule->lock_on_active) {
        --lock_on_active_count_;
      }
      slot.alive = false;
      --active_count_;
      return true;
    }

    auto it = overflow_map_.find(activation_hash);
    if (it == overflow_map_.end()) {
      return false;
    }
    if (it->second.rule->activation_group) {
      remove_from_activation_group(*it->second.rule->activation_group, activation_hash);
    }
    if (it->second.rule->lock_on_active) {
      --lock_on_active_count_;
    }
    overflow_map_.erase(it);
    --active_count_;
    return true;
  }

  std::optional<Activation> pop_next() {
    if (active_count_ == 0) {
      if (fast_mode_) {
        fast_stack_.clear();
      } else if (!agenda_queue_.empty()) {
        agenda_queue_ = {};
        fast_mode_ = true;
      }
      return std::nullopt;
    }

    std::string_view const current_focus =
        focus_stack_.empty() ? std::string_view("MAIN") : std::string_view(focus_stack_.back());
    bool const main_focus = (current_focus == "MAIN");

    if (fast_mode_) {
      std::vector<size_t> deferred_fast;
      while (!fast_stack_.empty()) {
        size_t const activation_hash = fast_stack_.back();
        fast_stack_.pop_back();

        Activation *candidate = nullptr;
        bool from_dense = false;
        std::unordered_map<size_t, Activation>::iterator overflow_it;

        if (activation_hash < dense_slots_.size()) {
          auto &slot = dense_slots_[activation_hash];
          if (!slot.alive) {
            continue;
          }
          candidate = &slot.activation;
          from_dense = true;
        } else {
          overflow_it = overflow_map_.find(activation_hash);
          if (overflow_it == overflow_map_.end()) {
            continue;
          }
          candidate = &overflow_it->second;
        }

        bool const in_focus = candidate->rule->agenda_group.has_value()
                                  ? (*candidate->rule->agenda_group == current_focus)
                                  : main_focus;
        if (in_focus) {
          Activation out = std::move(*candidate);
          if (out.rule->activation_group) {
            remove_from_activation_group(*out.rule->activation_group, activation_hash);
          }
          if (out.rule->lock_on_active) {
            --lock_on_active_count_;
          }
          if (from_dense) {
            dense_slots_[activation_hash].alive = false;
          } else {
            overflow_map_.erase(overflow_it);
          }
          --active_count_;
          for (auto it = deferred_fast.rbegin(); it != deferred_fast.rend(); ++it) {
            fast_stack_.push_back(*it);
          }
          return out;
        }
        deferred_fast.push_back(activation_hash);
      }

      for (auto it = deferred_fast.rbegin(); it != deferred_fast.rend(); ++it) {
        fast_stack_.push_back(*it);
      }
      return std::nullopt;
    }

    size_t stale_skipped = 0;
    std::vector<std::pair<int, size_t>> deferred;

    while (!agenda_queue_.empty()) {
      auto [salience, activation_hash] = agenda_queue_.top();
      agenda_queue_.pop();

      Activation *candidate = nullptr;
      bool from_dense = false;
      std::unordered_map<size_t, Activation>::iterator overflow_it;

      if (activation_hash < dense_slots_.size()) {
        auto &slot = dense_slots_[activation_hash];
        if (!slot.alive) {
          ++stale_skipped;
          continue;
        }
        candidate = &slot.activation;
        from_dense = true;
      } else {
        overflow_it = overflow_map_.find(activation_hash);
        if (overflow_it == overflow_map_.end()) {
          ++stale_skipped;
          continue;
        }
        candidate = &overflow_it->second;
      }

      bool const in_focus = candidate->rule->agenda_group.has_value()
                                ? (*candidate->rule->agenda_group == current_focus)
                                : main_focus;
      if (in_focus) {
        Activation out = std::move(*candidate);
        if (out.rule->activation_group) {
          remove_from_activation_group(*out.rule->activation_group, activation_hash);
        }
        if (out.rule->lock_on_active) {
          --lock_on_active_count_;
        }
        if (from_dense) {
          dense_slots_[activation_hash].alive = false;
        } else {
          overflow_map_.erase(overflow_it);
        }
        --active_count_;
        for (auto const &entry : deferred) {
          agenda_queue_.push(entry);
        }
        compact_if_needed(stale_skipped);
        return out;
      }
      deferred.push_back({salience, activation_hash});
    }

    for (auto const &entry : deferred) {
      agenda_queue_.push(entry);
    }
    compact_if_needed(stale_skipped);
    return std::nullopt;
  }

  void set_focus(std::string const &group_name) { focus_stack_.push_back(group_name); }

  std::string pop_focus() {
    if (focus_stack_.empty())
      return {};
    std::string top = std::move(focus_stack_.back());
    focus_stack_.pop_back();
    return top;
  }

  bool has_focus_override() const { return !focus_stack_.empty(); }

  std::string get_focus() const { return focus_stack_.empty() ? "MAIN" : focus_stack_.back(); }

  void clear_noloop() { no_loop_blocked_.clear(); }

  void block_noloop(size_t key) { no_loop_blocked_.insert(key); }

  bool is_noloop_blocked(size_t key) const { return no_loop_blocked_.count(key) > 0; }

  void clear_lock_on_active() { lock_on_active_blocked_.clear(); }

  bool is_lock_on_active_blocked(ParsedRule const *rule) const {
    return lock_on_active_blocked_.count(rule) > 0;
  }

  void seed_lock_on_active_for_focus() {
    lock_on_active_blocked_.clear();
    if (lock_on_active_count_ == 0) {
      return;
    }
    std::string_view const current_focus =
        focus_stack_.empty() ? std::string_view("MAIN") : std::string_view(focus_stack_.back());
    bool const main_focus = (current_focus == "MAIN");
    auto consider = [&](Activation const &activation) {
      if (!activation.rule || !activation.rule->lock_on_active) {
        return;
      }
      bool const matches = activation.rule->agenda_group.has_value()
                               ? (*activation.rule->agenda_group == current_focus)
                               : main_focus;
      if (matches) {
        lock_on_active_blocked_.insert(activation.rule);
      }
    };
    for (auto const &slot : dense_slots_) {
      if (slot.alive) {
        consider(slot.activation);
      }
    }
    for (auto const &[hash, activation] : overflow_map_) {
      (void)hash;
      consider(activation);
    }
  }

  void cancel_activation_group(std::string const &group_name, size_t except_hash) {
    auto group_it = activation_group_map_.find(group_name);
    if (group_it == activation_group_map_.end()) {
      return;
    }
    auto activations_to_cancel = group_it->second;
    activations_to_cancel.erase(except_hash);
    for (size_t cancel_hash : activations_to_cancel) {
      remove(cancel_hash);
    }
    auto again = activation_group_map_.find(group_name);
    if (again != activation_group_map_.end()) {
      again->second.erase(except_hash);
      if (again->second.empty()) {
        activation_group_map_.erase(again);
      }
    }
  }

  void clear_activation_groups() { activation_group_map_.clear(); }

  void remove_activations_with_fact_id(int64_t fact_id) {
    if (active_count_ == 0) {
      return;
    }
    std::vector<size_t> to_remove;
    auto check_activation = [&](size_t hash, Activation const &activation) {
      if (!activation.token.wme) {
        return;
      }
      auto curr = activation.token.wme;
      while (curr && curr->depth > 0) {
        if (curr->fact && curr->fact->id == fact_id) {
          to_remove.push_back(hash);
          break;
        }
        curr = curr->parent;
      }
    };
    for (size_t h = 0; h < dense_slots_.size(); ++h) {
      if (dense_slots_[h].alive) {
        check_activation(h, dense_slots_[h].activation);
      }
    }
    for (auto const &[hash, activation] : overflow_map_) {
      check_activation(hash, activation);
    }
    for (size_t hash : to_remove) {
      remove(hash);
    }
  }

  std::size_t size() const { return active_count_; }

private:
  static constexpr size_t kDenseLimit = 1u << 20;

  struct DenseSlot {
    Activation activation{};
    bool alive = false;
  };

  void promote_to_heap() {
    if (!fast_mode_) return;
    fast_mode_ = false;
    for (size_t h : fast_stack_) {
      agenda_queue_.push({fast_salience_, h});
    }
    fast_stack_.clear();
  }

  void remove_from_activation_group(std::string const &group, size_t activation_hash) {
    auto group_it = activation_group_map_.find(group);
    if (group_it != activation_group_map_.end()) {
      group_it->second.erase(activation_hash);
      if (group_it->second.empty()) {
        activation_group_map_.erase(group_it);
      }
    }
  }

  void recompute_lock_on_active_count() {
    size_t count = 0;
    for (auto const &slot : dense_slots_) {
      if (slot.alive && slot.activation.rule && slot.activation.rule->lock_on_active) {
        ++count;
      }
    }
    for (auto const &[hash, act] : overflow_map_) {
      (void)hash;
      if (act.rule && act.rule->lock_on_active) {
        ++count;
      }
    }
    lock_on_active_count_ = count;
  }

  void compact_if_needed(size_t stale_skipped) {
    if (stale_skipped <= 64) {
      return;
    }
    if (agenda_queue_.size() <= active_count_ * 2) {
      return;
    }
    std::priority_queue<std::pair<int, size_t>> compacted;
    for (size_t h = 0; h < dense_slots_.size(); ++h) {
      if (dense_slots_[h].alive) {
        compacted.push({dense_slots_[h].activation.rule->salience, h});
      }
    }
    for (auto const &[hash, activation] : overflow_map_) {
      compacted.push({activation.rule->salience, hash});
    }
    agenda_queue_ = std::move(compacted);
  }

  std::vector<std::string> focus_stack_;
  std::vector<DenseSlot> dense_slots_;
  std::unordered_map<size_t, Activation> overflow_map_;
  size_t active_count_ = 0;
  size_t lock_on_active_count_ = 0;
  bool fast_mode_ = true;
  int fast_salience_ = 0;
  std::vector<size_t> fast_stack_;
  std::priority_queue<std::pair<int, size_t>> agenda_queue_;
  std::unordered_set<size_t> no_loop_blocked_;
  std::unordered_set<ParsedRule const *> lock_on_active_blocked_;
  std::unordered_map<std::string, std::unordered_set<size_t>> activation_group_map_;
  std::priority_queue<DelayedActivation, std::vector<DelayedActivation>,
                      std::greater<DelayedActivation>>
      delayed_activations_;
};

#endif // AGENDA_HPP
