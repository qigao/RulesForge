#include "rete/phreak_memory.hpp"

#include "rete/nodes.hpp"
#include "runtime/agenda.hpp"
#include "runtime/stateful_session.hpp"

#include <algorithm>
#include <new>

namespace rulesforge {

PhreakRuntime::PhreakRuntime() {
  object_pool_config_t right_cfg{};
  right_cfg.object_size = sizeof(RightTuple);
  right_cfg.initial_capacity = 256;
  right_cfg.max_capacity = 0;
  right_cfg.zero_on_alloc = false;
  right_tuple_pool_ = object_pool_create(&right_cfg);
  if (!right_tuple_pool_) throw std::bad_alloc();

  object_pool_config_t left_cfg{};
  left_cfg.object_size = sizeof(LeftTuple);
  left_cfg.initial_capacity = 256;
  left_cfg.max_capacity = 0;
  left_cfg.zero_on_alloc = false;
  left_tuple_pool_ = object_pool_create(&left_cfg);
  if (!left_tuple_pool_) {
    object_pool_destroy(right_tuple_pool_);
    right_tuple_pool_ = nullptr;
    throw std::bad_alloc();
  }
}

PhreakRuntime::~PhreakRuntime() {
  if (right_tuple_pool_) {
    object_pool_destroy(right_tuple_pool_);
    right_tuple_pool_ = nullptr;
  }
  if (left_tuple_pool_) {
    object_pool_destroy(left_tuple_pool_);
    left_tuple_pool_ = nullptr;
  }
}

RightTuple *PhreakRuntime::alloc_right_tuple() {
  void *p = object_pool_alloc(right_tuple_pool_);
  if (!p) throw std::bad_alloc();
  return new (p) RightTuple{};
}

void PhreakRuntime::free_right_tuple(RightTuple *rt) {
  if (rt) {
    object_pool_free(right_tuple_pool_, rt);
  }
}

LeftTuple *PhreakRuntime::alloc_left_tuple() {
  void *p = object_pool_alloc(left_tuple_pool_);
  if (!p) throw std::bad_alloc();
  return new (p) LeftTuple{};
}

void PhreakRuntime::free_left_tuple(LeftTuple *lt) {
  if (lt) {
    object_pool_free(left_tuple_pool_, lt);
  }
}

void PhreakRuntime::init(PhreakPlan const *plan) {
  plan_ = plan;
  reset();
}

void PhreakRuntime::reset() {
  // Return all staged tuples to pools before resetting vectors.
  for (auto &sets : node_right_sets_) {
    auto drain = [&](IntrusiveRightList &list) {
      RightTuple *cur = list.head;
      while (cur) {
        RightTuple *next = cur->staged_next;
        free_right_tuple(cur);
        cur = next;
      }
      list.clear();
    };
    drain(sets.inserts);
    drain(sets.updates);
    drain(sets.deletes);
    sets.by_fact_id.clear();
    sets.committed_right_count = 0;
  }
  for (auto &seg : segment_memories_) {
    auto drain = [&](IntrusiveLeftList &list) {
      LeftTuple *cur = list.head;
      while (cur) {
        LeftTuple *next = cur->staged_next;
        free_left_tuple(cur);
        cur = next;
      }
      list.clear();
    };
    drain(seg.staged_left_tuples.inserts);
    drain(seg.staged_left_tuples.updates);
    drain(seg.staged_left_tuples.deletes);
    seg.staged_left_tuples.by_wme.clear();
  }
  pending_delete_paths_.clear();
  paths_evaluated_ = 0;
  segments_evaluated_ = 0;
  right_tuples_coalesced_ = 0;

  if (!plan_) {
    node_right_sets_.clear();
    segment_memories_.clear();
    rule_memories_.clear();
    return;
  }

  node_right_sets_.clear();
  node_right_sets_.resize(plan_->node_info.size());

  segment_memories_.clear();
  segment_memories_.resize(plan_->segments.size());
  for (size_t i = 0; i < plan_->segments.size(); ++i) {
    auto &sm = segment_memories_[i];
    sm.segment_id = static_cast<uint32_t>(i);
    sm.all_linked_mask = plan_->segments[i].all_linked_mask;
    sm.linked_node_mask = 0;
    sm.dirty = false;
    sm.has_deletes = false;
  }

  rule_memories_.clear();
  rule_memories_.resize(plan_->paths.size());
  for (size_t i = 0; i < plan_->paths.size(); ++i) {
    auto const &pp = plan_->paths[i];
    auto &rm = rule_memories_[i];
    rm.path_id = static_cast<uint32_t>(i);
    rm.all_linked_segment_mask = pp.all_linked_segment_mask;
    rm.linked_segment_mask = 0;
    rm.extra_all_linked_segment_masks = pp.extra_linked_segment_masks;
    rm.extra_linked_segment_masks.assign(pp.extra_linked_segment_masks.size(), 0ULL);
    rm.queued_in_agenda = false;
    rm.dirty = false;
    rm.has_pending_deletes = false;
  }
}

bool PhreakRuntime::segment_has_staged_work(uint32_t seg_id) const noexcept {
  if (!plan_ || seg_id >= segment_memories_.size()) return false;
  auto const &sm = segment_memories_[seg_id];
  if (!sm.staged_left_tuples.empty()) return true;
  auto const &proto = plan_->segments[seg_id];
  for (auto *node : proto.nodes) {
    if (node && node->id >= 0 && static_cast<size_t>(node->id) < node_right_sets_.size()) {
      if (!node_right_sets_[static_cast<size_t>(node->id)].empty()) return true;
    }
  }
  return false;
}

void PhreakRuntime::schedule_path_if_ready(uint32_t path_id, Agenda &agenda) {
  auto const &pp = plan_->paths[path_id];
  if (!pp.lazy_eval_enabled || pp.is_query) return;
  auto &rm = rule_memories_[path_id];
  if (rm.queued_in_agenda) return;
  if (!rm.dirty && !rm.has_pending_deletes) return;
  // Schedule when fully linked OR when deletes must flush existing activations.
  if (rm.is_linked() || rm.has_pending_deletes) {
    rm.queued_in_agenda = true;
    agenda.queue_rule(path_id, pp.agenda_group, pp.salience);
  }
}

void PhreakRuntime::propagate_segment_link_change(uint32_t seg_id, bool now_linked,
                                                  Agenda &agenda) {
  auto const &seg_proto = plan_->segments[seg_id];
  if (seg_proto.all_linked_mask == 0) return;

  for (uint32_t path_id : seg_proto.path_indices) {
    auto const &pp = plan_->paths[path_id];
    if (!pp.lazy_eval_enabled) continue;
    auto &rm = rule_memories_[path_id];
    // Find position k of seg_id in pp.segment_ids (typically 1..4 segments).
    for (size_t k = 0; k < pp.segment_ids.size(); ++k) {
      if (pp.segment_ids[k] != seg_id) continue;
      if (k < 64u) {
        uint64_t const bit = uint64_t{1} << k;
        if (now_linked) rm.linked_segment_mask |= bit;
        else rm.linked_segment_mask &= ~bit;
      } else {
        size_t const word = (k - 64u) / 64u;
        uint64_t const bit = uint64_t{1} << ((k - 64u) % 64u);
        if (now_linked) rm.extra_linked_segment_masks[word] |= bit;
        else rm.extra_linked_segment_masks[word] &= ~bit;
      }
      break;
    }
    if (now_linked) {
      schedule_path_if_ready(path_id, agenda);
    }
  }
}

void PhreakRuntime::mark_segment_dirty_and_schedule(uint32_t seg_id, bool has_delete,
                                                    Agenda &agenda) {
  auto &sm = segment_memories_[seg_id];
  sm.dirty = true;
  if (has_delete) sm.has_deletes = true;

  auto const &seg_proto = plan_->segments[seg_id];
  for (uint32_t path_id : seg_proto.path_indices) {
    auto const &pp = plan_->paths[path_id];
    if (!pp.lazy_eval_enabled) continue;
    auto &rm = rule_memories_[path_id];
    rm.dirty = true;
    if (has_delete) {
      if (!rm.has_pending_deletes) {
        rm.has_pending_deletes = true;
        pending_delete_paths_.push_back(path_id);
      }
    }
    if (!pp.is_query) {
      schedule_path_if_ready(path_id, agenda);
    }
  }
}

void PhreakRuntime::update_node_link_and_schedule(NodeSegmentInfo const &info,
                                                  RightTupleSets const &sets,
                                                  bool has_delete, Agenda &agenda) {
  auto &sm = segment_memories_[info.segment_id];
  if (info.node_bit_mask != 0) {
    bool const was_seg_linked = sm.is_linked();
    bool const node_has_right = sets.effective_right_count() > 0;
    if (node_has_right) {
      sm.linked_node_mask |= info.node_bit_mask;
    } else {
      sm.linked_node_mask &= ~info.node_bit_mask;
    }
    bool const now_seg_linked = sm.is_linked();
    if (was_seg_linked != now_seg_linked) {
      propagate_segment_link_change(info.segment_id, now_seg_linked, agenda);
    }
  }
  mark_segment_dirty_and_schedule(info.segment_id, has_delete, agenda);
}

bool PhreakRuntime::stage_right_activate(ReteNode const &node, Fact *fact,
                                         PropagationType p_type, Agenda &agenda) {
  if (!plan_ || !plan_->has_lazy_paths || !fact) return false;
  auto const *info = plan_->info_for_node(node.id);
  if (!info || !info->lazy_right_staging) return false;

  auto &sets = node_right_sets_[static_cast<size_t>(node.id)];
  int64_t const fid = fact->id;
  bool triggers_delete_flush = false;

  auto existing_it = sets.by_fact_id.find(fid);
  if (p_type == PropagationType::ASSERT) {
    if (existing_it != sets.by_fact_id.end()) {
      RightTuple *rt = existing_it->second;
      rt->fact = fact;
      if (rt->staged == StagedType::Delete) {
        sets.deletes.unlink(rt);
        rt->staged = StagedType::Update;
        sets.updates.push_back(rt);
        triggers_delete_flush = true;
      }
      // Already INSERT or UPDATE -> keep latest fact pointer.
    } else {
      RightTuple *rt = alloc_right_tuple();
      rt->fact = fact;
      rt->fact_id = fid;
      rt->staged = StagedType::Insert;
      sets.inserts.push_back(rt);
      sets.by_fact_id.emplace(fid, rt);
    }
  } else if (p_type == PropagationType::RETRACT) {
    if (existing_it != sets.by_fact_id.end()) {
      RightTuple *rt = existing_it->second;
      if (rt->staged == StagedType::Insert) {
        // Coalesce INSERT + DELETE before evaluation -> ZERO Beta work!
        sets.inserts.unlink(rt);
        sets.by_fact_id.erase(existing_it);
        free_right_tuple(rt);
        ++right_tuples_coalesced_;
      } else if (rt->staged == StagedType::Update) {
        sets.updates.unlink(rt);
        rt->fact = fact;
        rt->staged = StagedType::Delete;
        sets.deletes.push_back(rt);
        triggers_delete_flush = true;
      }
      // Already DELETE -> no-op.
    } else {
      RightTuple *rt = alloc_right_tuple();
      rt->fact = fact;
      rt->fact_id = fid;
      rt->staged = StagedType::Delete;
      sets.deletes.push_back(rt);
      sets.by_fact_id.emplace(fid, rt);
      triggers_delete_flush = true;
    }
  } else { // MODIFY
    if (existing_it != sets.by_fact_id.end()) {
      RightTuple *rt = existing_it->second;
      rt->fact = fact;
      if (rt->staged == StagedType::Delete) {
        sets.deletes.unlink(rt);
        rt->staged = StagedType::Update;
        sets.updates.push_back(rt);
        triggers_delete_flush = true;
      }
      // INSERT stays INSERT (will read modified bytes); UPDATE stays UPDATE.
    } else {
      RightTuple *rt = alloc_right_tuple();
      rt->fact = fact;
      rt->fact_id = fid;
      rt->staged = StagedType::Update;
      sets.updates.push_back(rt);
      sets.by_fact_id.emplace(fid, rt);
      triggers_delete_flush = true;
    }
  }

  // Note: for NotNode, INSERT can invalidate existing activations (so mark delete flush if needed).
  if (node.kind == NodeKind::Not && p_type == PropagationType::ASSERT) {
    triggers_delete_flush = true;
  }

  update_node_link_and_schedule(*info, sets, triggers_delete_flush, agenda);
  return true;
}

bool PhreakRuntime::stage_right_activate_batch(ReteNode const &node,
                                               std::vector<Fact *> const &facts,
                                               PropagationType p_type, Agenda &agenda) {
  if (!plan_ || !plan_->has_lazy_paths) return false;
  auto const *info = plan_->info_for_node(node.id);
  if (!info || !info->lazy_right_staging) return false;
  if (facts.empty()) return true;

  auto &sets = node_right_sets_[static_cast<size_t>(node.id)];
  bool triggers_delete_flush = (p_type != PropagationType::ASSERT) ||
                               (node.kind == NodeKind::Not && p_type == PropagationType::ASSERT);

  if (p_type == PropagationType::ASSERT) {
    sets.by_fact_id.reserve(sets.by_fact_id.size() + facts.size());
    for (Fact *fact : facts) {
      if (!fact) continue;
      int64_t const fid = fact->id;
      auto existing_it = sets.by_fact_id.find(fid);
      if (existing_it != sets.by_fact_id.end()) {
        RightTuple *rt = existing_it->second;
        rt->fact = fact;
        if (rt->staged == StagedType::Delete) {
          sets.deletes.unlink(rt);
          rt->staged = StagedType::Update;
          sets.updates.push_back(rt);
          triggers_delete_flush = true;
        }
      } else {
        RightTuple *rt = alloc_right_tuple();
        rt->fact = fact;
        rt->fact_id = fid;
        rt->staged = StagedType::Insert;
        sets.inserts.push_back(rt);
        sets.by_fact_id.emplace(fid, rt);
      }
    }
  } else {
    for (Fact *fact : facts) {
      if (!fact) continue;
      stage_right_activate(node, fact, p_type, agenda);
    }
    return true;
  }

  update_node_link_and_schedule(*info, sets, triggers_delete_flush, agenda);
  return true;
}

void PhreakRuntime::stage_left_tuple(uint32_t segment_id, Token const &token, Agenda &agenda) {
  auto &sm = segment_memories_[segment_id];
  auto &sets = sm.staged_left_tuples;
  TokenWME const *wme = token.wme;
  bool is_delete = (token.type == PropagationType::RETRACT);

  auto existing_it = sets.by_wme.find(wme);
  if (token.type == PropagationType::ASSERT) {
    if (existing_it != sets.by_wme.end()) {
      LeftTuple *lt = existing_it->second;
      if (lt->staged == StagedType::Delete) {
        sets.deletes.unlink(lt);
        lt->staged = StagedType::Update;
        sets.updates.push_back(lt);
        is_delete = true;
      }
    } else {
      LeftTuple *lt = alloc_left_tuple();
      lt->wme = wme;
      lt->staged = StagedType::Insert;
      sets.inserts.push_back(lt);
      sets.by_wme.emplace(wme, lt);
    }
  } else if (token.type == PropagationType::RETRACT) {
    if (existing_it != sets.by_wme.end()) {
      LeftTuple *lt = existing_it->second;
      if (lt->staged == StagedType::Insert) {
        sets.inserts.unlink(lt);
        sets.by_wme.erase(existing_it);
        free_left_tuple(lt);
      } else if (lt->staged == StagedType::Update) {
        sets.updates.unlink(lt);
        lt->staged = StagedType::Delete;
        sets.deletes.push_back(lt);
      }
    } else {
      LeftTuple *lt = alloc_left_tuple();
      lt->wme = wme;
      lt->staged = StagedType::Delete;
      sets.deletes.push_back(lt);
      sets.by_wme.emplace(wme, lt);
    }
  } else { // MODIFY
    if (existing_it != sets.by_wme.end()) {
      LeftTuple *lt = existing_it->second;
      if (lt->staged == StagedType::Delete) {
        sets.deletes.unlink(lt);
        lt->staged = StagedType::Update;
        sets.updates.push_back(lt);
      }
    } else {
      LeftTuple *lt = alloc_left_tuple();
      lt->wme = wme;
      lt->staged = StagedType::Update;
      sets.updates.push_back(lt);
      sets.by_wme.emplace(wme, lt);
    }
    is_delete = true;
  }

  mark_segment_dirty_and_schedule(segment_id, is_delete, agenda);
}

void PhreakRuntime::evaluate_segment(StatefulSession &session, uint32_t seg_id,
                                     uint32_t /*target_next_seg*/, Agenda & /*agenda*/) {
  auto &sm = segment_memories_[seg_id];
  auto const &proto = plan_->segments[seg_id];
  if (!sm.dirty && !segment_has_staged_work(seg_id)) {
    return;
  }

  sm.dirty = false;
  sm.has_deletes = false;
  ++segments_evaluated_;

  uint32_t const prev_eval_seg = session.set_phreak_eval_segment(seg_id);
  struct EvalScope {
    StatefulSession &s;
    uint32_t prev;
    ~EvalScope() { s.set_phreak_eval_segment(prev); }
  } scope{session, prev_eval_seg};

  // 1. Drain staged left tuples into proto.root_node (DELETE -> UPDATE -> INSERT).
  if (!sm.staged_left_tuples.empty() && proto.root_node) {
    auto &lsets = sm.staged_left_tuples;
    std::vector<TokenWME const *> del_wmes;
    std::vector<TokenWME const *> upd_wmes;
    std::vector<TokenWME const *> ins_wmes;

    auto extract = [&](IntrusiveLeftList &list, std::vector<TokenWME const *> &out) {
      out.reserve(list.count);
      LeftTuple *cur = list.head;
      while (cur) {
        LeftTuple *next = cur->staged_next;
        out.push_back(cur->wme);
        free_left_tuple(cur);
        cur = next;
      }
      list.clear();
    };
    extract(lsets.deletes, del_wmes);
    extract(lsets.updates, upd_wmes);
    extract(lsets.inserts, ins_wmes);
    lsets.by_wme.clear();

    for (auto const *wme : del_wmes) {
      proto.root_node->left_activate(session, Token{wme, PropagationType::RETRACT});
    }
    for (auto const *wme : upd_wmes) {
      proto.root_node->left_activate(session, Token{wme, PropagationType::RETRACT});
      proto.root_node->left_activate(session, Token{wme, PropagationType::ASSERT});
    }
    if (!ins_wmes.empty()) {
      if (ins_wmes.size() == 1) {
        proto.root_node->left_activate(session, Token{ins_wmes[0], PropagationType::ASSERT});
      } else {
        std::vector<Token> batch;
        batch.reserve(ins_wmes.size());
        for (auto const *wme : ins_wmes) batch.push_back(Token{wme, PropagationType::ASSERT});
        proto.root_node->left_activate_batch(session, batch);
      }
    }
  }

  // 2. Walk nodes in this segment in topological order, draining each node's RightTupleSets.
  for (ReteNode *node : proto.nodes) {
    if (!node || node->id < 0 || static_cast<size_t>(node->id) >= node_right_sets_.size()) continue;
    auto &rsets = node_right_sets_[static_cast<size_t>(node->id)];
    if (rsets.empty()) continue;

    std::vector<Fact *> del_facts;
    std::vector<Fact *> upd_facts;
    std::vector<Fact *> ins_facts;

    auto extract = [&](IntrusiveRightList &list, std::vector<Fact *> &out) {
      out.reserve(list.count);
      RightTuple *cur = list.head;
      while (cur) {
        RightTuple *next = cur->staged_next;
        out.push_back(cur->fact);
        free_right_tuple(cur);
        cur = next;
      }
      list.clear();
    };
    extract(rsets.deletes, del_facts);
    extract(rsets.updates, upd_facts);
    extract(rsets.inserts, ins_facts);
    rsets.by_fact_id.clear();

    // Update committed right count accurately.
    if (rsets.committed_right_count >= del_facts.size()) {
      rsets.committed_right_count -= del_facts.size();
    } else {
      rsets.committed_right_count = 0;
    }
    rsets.committed_right_count += ins_facts.size();

    // Re-sync node link bit against committed count after draining.
    auto const *info = plan_->info_for_node(node->id);
    if (info && info->node_bit_mask != 0) {
      if (rsets.committed_right_count > 0) sm.linked_node_mask |= info->node_bit_mask;
      else sm.linked_node_mask &= ~info->node_bit_mask;
    }

    for (Fact *f : del_facts) {
      node->right_activate(session, f, PropagationType::RETRACT);
    }
    for (Fact *f : upd_facts) {
      node->right_activate(session, f, PropagationType::MODIFY);
    }
    if (!ins_facts.empty()) {
      if (ins_facts.size() == 1) {
        node->right_activate(session, ins_facts[0], PropagationType::ASSERT);
      } else {
        node->right_activate_batch(session, ins_facts, PropagationType::ASSERT);
      }
    }
  }
}

void PhreakRuntime::evaluate_path(StatefulSession &session, uint32_t path_id, Agenda &agenda) {
  if (!plan_ || path_id >= plan_->paths.size()) return;
  auto const &pp = plan_->paths[path_id];
  auto &rm = rule_memories_[path_id];
  bool const had_pending_deletes = rm.has_pending_deletes;
  rm.queued_in_agenda = false;
  rm.dirty = false;
  rm.has_pending_deletes = false;

  if (!pp.lazy_eval_enabled) return;
  if (!pp.is_query && !rm.is_linked() && !had_pending_deletes) return;
  ++paths_evaluated_;

  for (size_t k = 0; k < pp.segment_ids.size(); ++k) {
    uint32_t const seg_id = pp.segment_ids[k];
    uint32_t const next_seg =
        (k + 1 < pp.segment_ids.size()) ? pp.segment_ids[k + 1] : kInvalidSegmentId;
    if (segment_memories_[seg_id].dirty || segment_has_staged_work(seg_id)) {
      evaluate_segment(session, seg_id, next_seg, agenda);
    }
  }
}

void PhreakRuntime::flush_auto_focus_paths(StatefulSession &session, Agenda &agenda) {
  if (!plan_ || plan_->auto_focus_paths.empty()) return;
  for (uint32_t path_id : plan_->auto_focus_paths) {
    auto const &rm = rule_memories_[path_id];
    if ((rm.dirty || rm.has_pending_deletes) && (rm.is_linked() || rm.has_pending_deletes)) {
      evaluate_path(session, path_id, agenda);
    }
  }
}

void PhreakRuntime::flush_lock_on_active_paths(StatefulSession &session, Agenda &agenda) {
  if (!plan_ || plan_->lock_on_active_paths.empty()) return;
  std::string const current_focus = agenda.get_focus();
  for (uint32_t path_id : plan_->lock_on_active_paths) {
    auto const &pp = plan_->paths[path_id];
    if (pp.agenda_group != current_focus) continue;
    auto const &rm = rule_memories_[path_id];
    if ((rm.dirty || rm.has_pending_deletes) && (rm.is_linked() || rm.has_pending_deletes)) {
      evaluate_path(session, path_id, agenda);
    }
  }
}

void PhreakRuntime::flush_restricted_paths(StatefulSession &session, Agenda &agenda) {
  if (!enabled()) return;
  for (auto const &path : plan_->paths) {
    auto const *rule = path.rule;
    if (!path.lazy_eval_enabled || !rule) continue;
    if (!rule->no_loop && !agenda.is_lock_on_active_blocked(rule) &&
        !(rule->activation_group && agenda.is_activation_group_fired(*rule->activation_group))) {
      continue;
    }
    auto const &rm = rule_memories_[path.path_id];
    if ((rm.dirty && rm.is_linked()) || rm.has_pending_deletes) {
      evaluate_path(session, path.path_id, agenda);
    }
  }
}

void PhreakRuntime::flush_delete_paths(StatefulSession &session, Agenda &agenda) {
  if (!plan_ || pending_delete_paths_.empty()) return;
  auto paths = std::move(pending_delete_paths_);
  pending_delete_paths_.clear();
  paths_evaluated_ = 0;
  segments_evaluated_ = 0;
  right_tuples_coalesced_ = 0;
  for (uint32_t path_id : paths) {
    if (path_id < rule_memories_.size() && rule_memories_[path_id].has_pending_deletes) {
      evaluate_path(session, path_id, agenda);
    }
  }
}

void PhreakRuntime::flush_all_linked_in_focus(StatefulSession &session, Agenda &agenda) {
  if (!plan_ || !plan_->has_lazy_paths) return;
  while (auto path_id = agenda.pop_next_rule()) {
    evaluate_path(session, *path_id, agenda);
  }
}

} // namespace rulesforge
