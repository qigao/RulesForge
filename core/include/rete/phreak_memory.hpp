#pragma once

#include "model/token.hpp"
#include "rete/compiler/segment_builder.hpp"
#include "rete/network_memory.hpp"

#include <memory/object_pool.h>

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

class Agenda;
class StatefulSession;

namespace rulesforge {

enum class StagedType : uint8_t {
  None = 0,
  Insert = 1,
  Update = 2,
  Delete = 3,
};

// Pooled intrusive RightTuple for PHREAK set-oriented staging at Beta nodes.
struct RightTuple {
  Fact *fact = nullptr;
  int64_t fact_id = 0;
  StagedType staged = StagedType::None;
  RightTuple *staged_prev = nullptr;
  RightTuple *staged_next = nullptr;
};

// Pooled intrusive LeftTuple for PHREAK cross-segment staging.
struct LeftTuple {
  TokenWME const *wme = nullptr;
  StagedType staged = StagedType::None;
  LeftTuple *staged_prev = nullptr;
  LeftTuple *staged_next = nullptr;
  LeftTuple *peer = nullptr;
  LeftTuple *first_child = nullptr;
};

struct IntrusiveRightList {
  RightTuple *head = nullptr;
  RightTuple *tail = nullptr;
  size_t count = 0;

  bool empty() const noexcept { return head == nullptr; }

  void push_back(RightTuple *node) noexcept {
    node->staged_prev = tail;
    node->staged_next = nullptr;
    if (tail) {
      tail->staged_next = node;
    } else {
      head = node;
    }
    tail = node;
    ++count;
  }

  void unlink(RightTuple *node) noexcept {
    if (node->staged_prev) {
      node->staged_prev->staged_next = node->staged_next;
    } else {
      head = node->staged_next;
    }
    if (node->staged_next) {
      node->staged_next->staged_prev = node->staged_prev;
    } else {
      tail = node->staged_prev;
    }
    node->staged_prev = nullptr;
    node->staged_next = nullptr;
    if (count > 0) --count;
  }

  void clear() noexcept {
    head = nullptr;
    tail = nullptr;
    count = 0;
  }
};

struct IntrusiveLeftList {
  LeftTuple *head = nullptr;
  LeftTuple *tail = nullptr;
  size_t count = 0;

  bool empty() const noexcept { return head == nullptr; }

  void push_back(LeftTuple *node) noexcept {
    node->staged_prev = tail;
    node->staged_next = nullptr;
    if (tail) {
      tail->staged_next = node;
    } else {
      head = node;
    }
    tail = node;
    ++count;
  }

  void unlink(LeftTuple *node) noexcept {
    if (node->staged_prev) {
      node->staged_prev->staged_next = node->staged_next;
    } else {
      head = node->staged_next;
    }
    if (node->staged_next) {
      node->staged_next->staged_prev = node->staged_prev;
    } else {
      tail = node->staged_prev;
    }
    node->staged_prev = nullptr;
    node->staged_next = nullptr;
    if (count > 0) --count;
  }

  void clear() noexcept {
    head = nullptr;
    tail = nullptr;
    count = 0;
  }
};

struct RightTupleSets {
  IntrusiveRightList inserts;
  IntrusiveRightList updates;
  IntrusiveRightList deletes;
  // O(1) lookup by fact->id for staging coalescing (INSERT+DELETE = no-op!).
  FlatHashMap<int64_t, RightTuple *> by_fact_id;
  // Tracks number of live right facts (committed + staged inserts - staged deletes) for link bit.
  size_t committed_right_count = 0;

  bool empty() const noexcept { return inserts.empty() && updates.empty() && deletes.empty(); }
  size_t effective_right_count() const noexcept {
    size_t const added = committed_right_count + inserts.count;
    return added > deletes.count ? (added - deletes.count) : 0;
  }
};

struct LeftTupleSets {
  IntrusiveLeftList inserts;
  IntrusiveLeftList updates;
  IntrusiveLeftList deletes;
  FlatHashMap<TokenWME const *, LeftTuple *> by_wme;

  bool empty() const noexcept { return inserts.empty() && updates.empty() && deletes.empty(); }
};

struct SegmentMemory {
  uint32_t segment_id = 0;
  uint64_t linked_node_mask = 0;
  uint64_t all_linked_mask = 0;
  bool dirty = false;
  bool has_deletes = false;
  LeftTupleSets staged_left_tuples;

  bool is_linked() const noexcept { return linked_node_mask == all_linked_mask; }
};

struct RuleMemory {
  uint32_t path_id = 0;
  uint64_t linked_segment_mask = 0;
  uint64_t all_linked_segment_mask = 0;
  std::vector<uint64_t> extra_linked_segment_masks;
  std::vector<uint64_t> extra_all_linked_segment_masks;
  bool queued_in_agenda = false;
  bool dirty = false;
  bool has_pending_deletes = false;

  bool is_linked() const noexcept {
    if (linked_segment_mask != all_linked_segment_mask) return false;
    for (size_t i = 0; i < extra_all_linked_segment_masks.size(); ++i) {
      if (extra_linked_segment_masks[i] != extra_all_linked_segment_masks[i]) return false;
    }
    return true;
  }
};

class PhreakRuntime {
public:
  PhreakRuntime();
  ~PhreakRuntime();
  PhreakRuntime(PhreakRuntime const &) = delete;
  PhreakRuntime &operator=(PhreakRuntime const &) = delete;

  void init(PhreakPlan const *plan);
  void reset();

  bool enabled() const noexcept { return plan_ != nullptr && plan_->has_lazy_paths; }
  PhreakPlan const *plan() const noexcept { return plan_; }

  bool should_stage_right(int node_id) const noexcept {
    if (!plan_ || !plan_->has_lazy_paths) return false;
    auto const *info = plan_->info_for_node(node_id);
    return info != nullptr && info->lazy_right_staging;
  }

  // Stage a right-activation into pooled RightTupleSets with O(1) coalescing & bitmask linking.
  // Returns true if handled via PHREAK staging (caller returns immediately).
  bool stage_right_activate(ReteNode const &node, Fact *fact, PropagationType p_type,
                            Agenda &agenda);
  bool stage_right_activate_batch(ReteNode const &node, std::vector<Fact *> const &facts,
                                  PropagationType p_type, Agenda &agenda);

  // Stage a left-activation into a sibling segment's LeftTupleSets.
  void stage_left_tuple(uint32_t segment_id, Token const &token, Agenda &agenda);

  // Evaluate a single PHREAK rule path (or query path) segment-by-segment.
  void evaluate_path(StatefulSession &session, uint32_t path_id, Agenda &agenda);

  // Flush any dirty auto-focus or lock-on-active paths, or synchronous deletes when listeners/TMS active.
  void flush_auto_focus_paths(StatefulSession &session, Agenda &agenda);
  void flush_lock_on_active_paths(StatefulSession &session, Agenda &agenda);
  void flush_restricted_paths(StatefulSession &session, Agenda &agenda);
  void flush_delete_paths(StatefulSession &session, Agenda &agenda);
  void flush_all_linked_in_focus(StatefulSession &session, Agenda &agenda);

  // Check if a segment has any staged work.
  bool segment_has_staged_work(uint32_t seg_id) const noexcept;
  bool has_pending_delete_paths() const noexcept { return !pending_delete_paths_.empty(); }

  RightTupleSets &right_sets_for_node(int node_id) {
    return node_right_sets_[static_cast<size_t>(node_id)];
  }
  SegmentMemory &segment_memory(uint32_t seg_id) { return segment_memories_[seg_id]; }
  RuleMemory &rule_memory(uint32_t path_id) { return rule_memories_[path_id]; }

  uint64_t paths_evaluated() const noexcept { return paths_evaluated_; }
  uint64_t segments_evaluated() const noexcept { return segments_evaluated_; }
  uint64_t right_tuples_coalesced() const noexcept { return right_tuples_coalesced_; }

private:
  RightTuple *alloc_right_tuple();
  void free_right_tuple(RightTuple *rt);
  LeftTuple *alloc_left_tuple();
  void free_left_tuple(LeftTuple *lt);

  void update_node_link_and_schedule(NodeSegmentInfo const &info, RightTupleSets const &sets,
                                     bool has_delete, Agenda &agenda);
  void propagate_segment_link_change(uint32_t seg_id, bool now_linked, Agenda &agenda);
  void mark_segment_dirty_and_schedule(uint32_t seg_id, bool has_delete, Agenda &agenda);
  void schedule_path_if_ready(uint32_t path_id, Agenda &agenda);

  void evaluate_segment(StatefulSession &session, uint32_t seg_id, uint32_t target_next_seg,
                        Agenda &agenda);

  PhreakPlan const *plan_ = nullptr;
  object_pool_t *right_tuple_pool_ = nullptr;
  object_pool_t *left_tuple_pool_ = nullptr;
  std::vector<RightTupleSets> node_right_sets_;
  std::vector<SegmentMemory> segment_memories_;
  std::vector<RuleMemory> rule_memories_;
  std::vector<uint32_t> pending_delete_paths_;
  uint64_t paths_evaluated_ = 0;
  uint64_t segments_evaluated_ = 0;
  uint64_t right_tuples_coalesced_ = 0;
};

} // namespace rulesforge
