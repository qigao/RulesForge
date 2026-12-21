#ifndef AGENDA_HPP
#define AGENDA_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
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

// Per-AgendaGroup priority-queue Agenda with PHREAK RuleAgendaItem scheduling.
// Popping from the active focus group is O(1) in fast mode or O(log G) with mixed
// saliences, with zero scanning of non-focused AgendaGroups.
class Agenda {
public:
  void add(Activation const &activation) {
    size_t const h = activation.hash_value;
    std::string_view const group_name =
        (activation.rule && activation.rule->agenda_group.has_value())
            ? std::string_view(*activation.rule->agenda_group)
            : std::string_view("MAIN");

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
        ++group_for(group_name).active_count;
        if (activation.rule && activation.rule->lock_on_active) {
          ++lock_on_active_count_;
        }
      } else {
        std::string_view const old_group =
            (slot.activation.rule && slot.activation.rule->agenda_group.has_value())
                ? std::string_view(*slot.activation.rule->agenda_group)
                : std::string_view("MAIN");
        if (old_group != group_name) {
          auto &og = group_for(old_group);
          if (og.active_count > 0) --og.active_count;
          ++group_for(group_name).active_count;
        }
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
        ++group_for(group_name).active_count;
        if (activation.rule && activation.rule->lock_on_active) {
          ++lock_on_active_count_;
        }
      } else {
        recompute_lock_on_active_count();
      }
    }

    int const sal = activation.rule ? activation.rule->salience : 0;
    auto &grp = group_for(group_name);
    if (grp.fast_mode) {
      if (grp.fast_stack.empty()) {
        grp.fast_salience = sal;
        grp.fast_stack.push_back(h);
      } else if (sal == grp.fast_salience && h > grp.fast_stack.back()) {
        grp.fast_stack.push_back(h);
      } else {
        promote_group_to_heap(grp);
        grp.heap.push({sal, h});
      }
    } else {
      grp.heap.push({sal, h});
    }

    if (activation.rule && activation.rule->activation_group) {
      activation_group_map_[*activation.rule->activation_group].insert(h);
    }
  }

  void add_batch(std::vector<Activation> const &activations) {
    for (auto const &activation : activations) {
      add(activation);
    }
  }

  bool remove(size_t activation_hash) {
    if (activation_hash < dense_slots_.size()) {
      auto &slot = dense_slots_[activation_hash];
      if (!slot.alive) {
        return false;
      }
      if (slot.activation.rule && slot.activation.rule->activation_group) {
        remove_from_activation_group(*slot.activation.rule->activation_group, activation_hash);
      }
      if (slot.activation.rule && slot.activation.rule->lock_on_active) {
        --lock_on_active_count_;
      }
      std::string_view const gname =
          (slot.activation.rule && slot.activation.rule->agenda_group.has_value())
              ? std::string_view(*slot.activation.rule->agenda_group)
              : std::string_view("MAIN");
      if (auto *grp = find_group(gname); grp && grp->active_count > 0) {
        --grp->active_count;
      }
      slot.alive = false;
      --active_count_;
      return true;
    }

    auto it = overflow_map_.find(activation_hash);
    if (it == overflow_map_.end()) {
      return false;
    }
    if (it->second.rule && it->second.rule->activation_group) {
      remove_from_activation_group(*it->second.rule->activation_group, activation_hash);
    }
    if (it->second.rule && it->second.rule->lock_on_active) {
      --lock_on_active_count_;
    }
    std::string_view const gname =
        (it->second.rule && it->second.rule->agenda_group.has_value())
            ? std::string_view(*it->second.rule->agenda_group)
            : std::string_view("MAIN");
    if (auto *grp = find_group(gname); grp && grp->active_count > 0) {
      --grp->active_count;
    }
    overflow_map_.erase(it);
    --active_count_;
    return true;
  }

  // --- PHREAK RuleAgendaItem scheduling (per AgendaGroup) ---
  void queue_rule(uint32_t path_id, std::string_view group_name, int salience) {
    auto &grp = group_for(group_name);
    grp.rule_queue.push({salience, path_id});
    ++pending_rule_total_;
  }

  bool has_pending_rules_in_focus() const noexcept {
    auto const *grp = find_group(current_focus_view());
    return grp != nullptr && !grp->rule_queue.empty();
  }

  bool has_any_pending_rules() const noexcept { return pending_rule_total_ > 0; }

  // Peek the highest salience of any live activation in the current focus group.
  std::optional<int> peek_top_activation_salience() {
    auto *grp = find_group(current_focus_view());
    if (!grp || grp->active_count == 0) {
      if (grp) reset_empty_group_queue(*grp);
      return std::nullopt;
    }
    if (grp->fast_mode) {
      while (!grp->fast_stack.empty()) {
        if (is_alive(grp->fast_stack.back())) {
          return grp->fast_salience;
        }
        grp->fast_stack.pop_back();
      }
      return std::nullopt;
    }
    while (!grp->heap.empty()) {
      if (is_alive(grp->heap.top().second)) {
        return grp->heap.top().first;
      }
      grp->heap.pop();
    }
    return std::nullopt;
  }

  // Pop the highest-priority PHREAK RuleAgendaItem in the current focus group if
  // its salience is >= min_salience (or unconditionally if no activation exists).
  std::optional<uint32_t> pop_next_rule(std::optional<int> min_salience = std::nullopt) {
    auto *grp = find_group(current_focus_view());
    if (!grp || grp->rule_queue.empty()) {
      return std::nullopt;
    }
    if (min_salience.has_value() && grp->rule_queue.top().first < *min_salience) {
      return std::nullopt;
    }
    uint32_t const path_id = grp->rule_queue.top().second;
    grp->rule_queue.pop();
    if (pending_rule_total_ > 0) --pending_rule_total_;
    return path_id;
  }

  std::optional<Activation> pop_next() {
    auto *grp = find_group(current_focus_view());
    if (!grp || grp->active_count == 0) {
      if (grp) reset_empty_group_queue(*grp);
      return std::nullopt;
    }

    if (grp->fast_mode) {
      while (!grp->fast_stack.empty()) {
        size_t const activation_hash = grp->fast_stack.back();
        grp->fast_stack.pop_back();
        if (auto out = extract_alive(activation_hash, *grp)) {
          return out;
        }
      }
      return std::nullopt;
    }

    size_t stale_skipped = 0;
    while (!grp->heap.empty()) {
      size_t const activation_hash = grp->heap.top().second;
      grp->heap.pop();
      if (auto out = extract_alive(activation_hash, *grp)) {
        compact_group_if_needed(*grp, stale_skipped);
        return out;
      }
      ++stale_skipped;
    }
    compact_group_if_needed(*grp, stale_skipped);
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
    std::string_view const current_focus = current_focus_view();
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
    fired_activation_groups_.insert(group_name);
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

  bool is_activation_group_fired(std::string const &group_name) const {
    return fired_activation_groups_.count(group_name) > 0;
  }

  bool has_cycle_restrictions() const noexcept {
    return !no_loop_blocked_.empty() || !lock_on_active_blocked_.empty() ||
           !fired_activation_groups_.empty();
  }

  // The membership index follows live activations, including those left by a firing limit.
  void clear_activation_groups() { fired_activation_groups_.clear(); }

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

  struct GroupQueue {
    bool fast_mode = true;
    int fast_salience = 0;
    std::vector<size_t> fast_stack;
    std::priority_queue<std::pair<int, size_t>> heap;
    size_t active_count = 0;
    // PHREAK lazy RuleAgendaItems queued in this AgendaGroup: (salience, path_id).
    std::priority_queue<std::pair<int, uint32_t>> rule_queue;
  };

  std::string_view current_focus_view() const noexcept {
    return focus_stack_.empty() ? std::string_view("MAIN") : std::string_view(focus_stack_.back());
  }

  GroupQueue &group_for(std::string_view name) {
    if (name == "MAIN" || name.empty()) {
      return main_group_;
    }
    auto it = extra_groups_.find(std::string(name));
    if (it != extra_groups_.end()) {
      return it->second;
    }
    return extra_groups_.emplace(std::string(name), GroupQueue{}).first->second;
  }

  GroupQueue *find_group(std::string_view name) noexcept {
    if (name == "MAIN" || name.empty()) {
      return &main_group_;
    }
    if (extra_groups_.empty()) return nullptr;
    auto it = extra_groups_.find(std::string(name));
    return it != extra_groups_.end() ? &it->second : nullptr;
  }

  GroupQueue const *find_group(std::string_view name) const noexcept {
    if (name == "MAIN" || name.empty()) {
      return &main_group_;
    }
    if (extra_groups_.empty()) return nullptr;
    auto it = extra_groups_.find(std::string(name));
    return it != extra_groups_.end() ? &it->second : nullptr;
  }

  bool is_alive(size_t activation_hash) const noexcept {
    if (activation_hash < dense_slots_.size()) {
      return dense_slots_[activation_hash].alive;
    }
    return overflow_map_.find(activation_hash) != overflow_map_.end();
  }

  std::optional<Activation> extract_alive(size_t activation_hash, GroupQueue &grp) {
    if (activation_hash < dense_slots_.size()) {
      auto &slot = dense_slots_[activation_hash];
      if (!slot.alive) return std::nullopt;
      Activation out = std::move(slot.activation);
      if (out.rule && out.rule->activation_group) {
        remove_from_activation_group(*out.rule->activation_group, activation_hash);
      }
      if (out.rule && out.rule->lock_on_active) {
        --lock_on_active_count_;
      }
      slot.alive = false;
      --active_count_;
      if (grp.active_count > 0) --grp.active_count;
      return out;
    }

    auto overflow_it = overflow_map_.find(activation_hash);
    if (overflow_it == overflow_map_.end()) return std::nullopt;
    Activation out = std::move(overflow_it->second);
    if (out.rule && out.rule->activation_group) {
      remove_from_activation_group(*out.rule->activation_group, activation_hash);
    }
    if (out.rule && out.rule->lock_on_active) {
      --lock_on_active_count_;
    }
    overflow_map_.erase(overflow_it);
    --active_count_;
    if (grp.active_count > 0) --grp.active_count;
    return out;
  }

  static void reset_empty_group_queue(GroupQueue &grp) {
    if (grp.fast_mode) {
      grp.fast_stack.clear();
    } else if (!grp.heap.empty()) {
      grp.heap = {};
      grp.fast_mode = true;
    }
  }

  static void promote_group_to_heap(GroupQueue &grp) {
    if (!grp.fast_mode) return;
    grp.fast_mode = false;
    for (size_t h : grp.fast_stack) {
      grp.heap.push({grp.fast_salience, h});
    }
    grp.fast_stack.clear();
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

  void compact_group_if_needed(GroupQueue &grp, size_t stale_skipped) {
    if (stale_skipped <= 64) {
      return;
    }
    if (grp.heap.size() <= grp.active_count * 2) {
      return;
    }
    std::string_view const focus = current_focus_view();
    bool const is_main = (focus == "MAIN");
    std::priority_queue<std::pair<int, size_t>> compacted;
    auto push_if_group = [&](size_t h, Activation const &act) {
      bool const in_grp = act.rule && act.rule->agenda_group.has_value()
                              ? (*act.rule->agenda_group == focus)
                              : is_main;
      if (in_grp) {
        compacted.push({act.rule ? act.rule->salience : 0, h});
      }
    };
    for (size_t h = 0; h < dense_slots_.size(); ++h) {
      if (dense_slots_[h].alive) {
        push_if_group(h, dense_slots_[h].activation);
      }
    }
    for (auto const &[hash, activation] : overflow_map_) {
      push_if_group(hash, activation);
    }
    grp.heap = std::move(compacted);
  }

  std::vector<std::string> focus_stack_;
  std::vector<DenseSlot> dense_slots_;
  std::unordered_map<size_t, Activation> overflow_map_;
  size_t active_count_ = 0;
  size_t lock_on_active_count_ = 0;
  size_t pending_rule_total_ = 0;
  GroupQueue main_group_;
  std::unordered_map<std::string, GroupQueue> extra_groups_;
  std::unordered_set<size_t> no_loop_blocked_;
  std::unordered_set<ParsedRule const *> lock_on_active_blocked_;
  std::unordered_map<std::string, std::unordered_set<size_t>> activation_group_map_;
  std::unordered_set<std::string> fired_activation_groups_;
};

#endif // AGENDA_HPP
