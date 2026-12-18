#include "rete/compiler/segment_builder.hpp"

#include "model/parsed_rule.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/nodes.hpp"

#include <algorithm>
#include <unordered_set>

namespace rulesforge {
namespace {

bool node_requires_right_link(NodeKind kind) noexcept {
  return kind == NodeKind::HashedJoin || kind == NodeKind::CrossProductJoin ||
         kind == NodeKind::Exists;
}

bool node_supports_right_staging(NodeKind kind) noexcept {
  return kind == NodeKind::HashedJoin || kind == NodeKind::CrossProductJoin ||
         kind == NodeKind::Not || kind == NodeKind::Exists;
}

bool is_segment_node(NodeKind kind) noexcept {
  switch (kind) {
    case NodeKind::HashedJoin:
    case NodeKind::CrossProductJoin:
    case NodeKind::Not:
    case NodeKind::Exists:
    case NodeKind::Accumulate:
    case NodeKind::Eval:
    case NodeKind::Unnest:
    case NodeKind::QueryInput:
    case NodeKind::QueryCall:
    case NodeKind::Terminal:
    case NodeKind::QueryTerminal:
      return true;
    default:
      return false;
  }
}

bool is_terminal_kind(NodeKind kind) noexcept {
  return kind == NodeKind::Terminal || kind == NodeKind::QueryTerminal;
}

// Find the unique beta/left parent of a beta/terminal node, or nullptr if root.
ReteNode *find_left_parent(ReteNode const *node) {
  if (!node) return nullptr;
  for (auto const &wp : node->get_parents()) {
    auto sp = wp.lock();
    if (!sp) continue;
    if (sp->is_beta_node()) {
      return sp.get();
    }
  }
  return nullptr;
}

// Count how many segment-participating children a node has.
size_t count_segment_children(ReteNode const *node) {
  size_t count = 0;
  for (auto *child : node->get_children_raw()) {
    if (child && is_segment_node(child->kind)) {
      ++count;
    }
  }
  return count;
}

} // namespace

std::unique_ptr<PhreakPlan> PhreakPlan::build(CompiledNetwork const &net) {
  auto plan = std::make_unique<PhreakPlan>();
  plan->node_info.resize(net.node_index.size());
  plan->has_query_call_nodes = !net.query_call_nodes.empty();

  // 1. Identify which nodes belong to parameterized/non-live query subnetworks
  //    (descendants of QueryInput nodes NOT in beta_root_nodes) or feed an AccumulateNode
  //    (which injects synthetic result facts into working memory).
  std::unordered_set<ReteNode const *> beta_roots(net.beta_root_nodes.begin(),
                                                  net.beta_root_nodes.end());
  std::unordered_set<ReteNode const *> query_input_subtree;
  std::vector<ReteNode const *> stack;
  for (auto const &sp : net.all_nodes) {
    if (sp && sp->kind == NodeKind::QueryInput && beta_roots.count(sp.get()) == 0) {
      stack.push_back(sp.get());
    }
  }
  while (!stack.empty()) {
    auto const *cur = stack.back();
    stack.pop_back();
    if (!query_input_subtree.insert(cur).second) continue;
    for (auto *child : cur->get_children_raw()) {
      if (child) stack.push_back(child);
    }
  }

  std::unordered_set<ReteNode const *> feeds_accumulate;
  for (auto const &sp : net.all_nodes) {
    if (sp && sp->kind == NodeKind::Accumulate) {
      ReteNode const *cur = sp.get();
      while (cur) {
        if (!feeds_accumulate.insert(cur).second) break;
        cur = find_left_parent(cur);
      }
    }
  }

  // 2. Partition Beta network into linear SegmentPrototypes split at fan-out boundaries
  //    and capped at kMaxNodesPerSegment (64 nodes) per segment.
  std::unordered_map<ReteNode const *, uint32_t> node_to_segment;

  auto build_segment_from = [&](auto &self, ReteNode *seg_root, uint32_t parent_seg) -> uint32_t {
    if (!seg_root || !is_segment_node(seg_root->kind)) return kInvalidSegmentId;
    if (auto it = node_to_segment.find(seg_root); it != node_to_segment.end()) {
      return it->second;
    }

    uint32_t const seg_id = static_cast<uint32_t>(plan->segments.size());
    plan->segments.emplace_back();
    auto &seg = plan->segments.back();
    seg.segment_id = seg_id;
    seg.parent_segment = parent_seg;
    seg.root_node = seg_root;

    ReteNode *cur = seg_root;
    while (cur && seg.nodes.size() < kMaxNodesPerSegment) {
      uint8_t const pos = static_cast<uint8_t>(seg.nodes.size());
      seg.nodes.push_back(cur);
      node_to_segment[cur] = seg_id;

      uint64_t const bit = node_requires_right_link(cur->kind) ? (uint64_t{1} << pos) : 0ULL;
      seg.all_linked_mask |= bit;
      if (cur->kind == NodeKind::QueryCall) {
        seg.contains_query_call = true;
      }

      if (cur->id >= 0 && static_cast<size_t>(cur->id) < plan->node_info.size()) {
        auto &ni = plan->node_info[static_cast<size_t>(cur->id)];
        ni.segment_id = seg_id;
        ni.pos_in_segment = pos;
        ni.node_bit_mask = bit;
      }

      if (is_terminal_kind(cur->kind)) {
        break;
      }

      size_t const child_count = count_segment_children(cur);
      if (child_count == 1 && seg.nodes.size() < kMaxNodesPerSegment) {
        ReteNode *only_child = nullptr;
        for (auto *ch : cur->get_children_raw()) {
          if (ch && is_segment_node(ch->kind)) {
            only_child = ch;
            break;
          }
        }
        // Only merge into the same segment if the child isn't already assigned to another segment.
        if (only_child && node_to_segment.find(only_child) == node_to_segment.end()) {
          cur = only_child;
          continue;
        }
      }
      break;
    }

    // Collect children of the tail node to spawn child segments.
    ReteNode *tail = plan->segments[seg_id].nodes.back();
    std::vector<ReteNode *> next_roots;
    for (auto *ch : tail->get_children_raw()) {
      if (ch && is_segment_node(ch->kind)) {
        next_roots.push_back(ch);
      }
    }
    for (auto *ch : next_roots) {
      uint32_t const child_seg_id = self(self, ch, seg_id);
      if (child_seg_id != kInvalidSegmentId) {
        auto &children_vec = plan->segments[seg_id].child_segments;
        if (std::find(children_vec.begin(), children_vec.end(), child_seg_id) ==
            children_vec.end()) {
          children_vec.push_back(child_seg_id);
        }
      }
    }

    return seg_id;
  };

  // Start from all beta root nodes (nodes with no beta parent).
  for (auto *root : net.beta_root_nodes) {
    if (root && is_segment_node(root->kind)) {
      build_segment_from(build_segment_from, root, kInvalidSegmentId);
    }
  }
  // Also cover any standalone segment roots not listed in beta_root_nodes (e.g. QueryInput).
  for (auto const &sp : net.all_nodes) {
    if (sp && is_segment_node(sp->kind) && !is_terminal_kind(sp->kind) &&
        find_left_parent(sp.get()) == nullptr) {
      build_segment_from(build_segment_from, sp.get(), kInvalidSegmentId);
    }
  }

  // 3. Determine which segments support lazy right-staging:
  //    A segment supports lazy staging if none of its nodes belong to a QueryInput subtree
  //    or feed an AccumulateNode (which injects synthetic result facts into working memory),
  //    and none of its nodes are QueryCall / Accumulate / Unnest / Eval that require eager sync.
  //    Note: Eval and Unnest work seamlessly in lazy segments when driven by RuleExecutor!
  auto is_segment_lazy_eligible = [&](SegmentPrototype const &seg) -> bool {
    for (auto *n : seg.nodes) {
      if (query_input_subtree.count(n) > 0) return false;
      if (feeds_accumulate.count(n) > 0) return false;
      if (n->kind == NodeKind::Accumulate || n->kind == NodeKind::QueryCall) {
        return false;
      }
    }
    return true;
  };

  for (auto &seg : plan->segments) {
    seg.lazy_staging_supported = is_segment_lazy_eligible(seg);
  }
  // A segment can only be lazy if its parent segment is also lazy (top-down closure).
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto &seg : plan->segments) {
      if (!seg.lazy_staging_supported) continue;
      if (seg.parent_segment != kInvalidSegmentId &&
          !plan->segments[seg.parent_segment].lazy_staging_supported) {
        seg.lazy_staging_supported = false;
        changed = true;
      }
      // Also, if ANY child segment is NOT lazy-eligible, this shared segment must stay eager
      // so the non-lazy child (e.g., Accumulate) receives left-activations immediately.
      for (uint32_t child_id : seg.child_segments) {
        if (!plan->segments[child_id].lazy_staging_supported) {
          seg.lazy_staging_supported = false;
          changed = true;
          break;
        }
      }
    }
  }

  // 4. Build PathPrototypes for every TerminalNode and QueryTerminalNode.
  auto collect_segments_for_terminal = [&](ReteNode *term) -> std::vector<uint32_t> {
    std::vector<uint32_t> segs;
    auto it = node_to_segment.find(term);
    if (it == node_to_segment.end()) return segs;
    uint32_t cur = it->second;
    while (cur != kInvalidSegmentId) {
      segs.push_back(cur);
      cur = plan->segments[cur].parent_segment;
    }
    std::reverse(segs.begin(), segs.end());
    return segs;
  };

  for (auto const &sp : net.all_nodes) {
    if (!sp) continue;
    if (sp->kind == NodeKind::Terminal) {
      auto *term = static_cast<TerminalNode *>(sp.get());
      uint32_t const path_id = static_cast<uint32_t>(plan->paths.size());
      PathPrototype path;
      path.path_id = path_id;
      path.terminal = term;
      path.rule = term->rule();
      if (path.rule) {
        path.salience = path.rule->salience;
        path.agenda_group = path.rule->agenda_group.value_or("MAIN");
        path.has_auto_focus = path.rule->auto_focus;
        path.has_lock_on_active = path.rule->lock_on_active;
      }
      path.segment_ids = collect_segments_for_terminal(term);
      path.is_direct_alpha_terminal = path.segment_ids.empty();

      bool all_segs_lazy = !path.segment_ids.empty();
      bool has_any_stageable_beta = false;
      for (size_t k = 0; k < path.segment_ids.size(); ++k) {
        auto &seg = plan->segments[path.segment_ids[k]];
        seg.path_indices.push_back(path_id);
        if (seg.contains_query_call) path.has_query_call = true;
        if (!seg.lazy_staging_supported) all_segs_lazy = false;
        for (auto *n : seg.nodes) {
          if (node_supports_right_staging(n->kind)) {
            has_any_stageable_beta = true;
          }
        }
        if (seg.all_linked_mask != 0) {
          if (k < 64u) {
            path.all_linked_segment_mask |= (uint64_t{1} << k);
          } else {
            size_t const word = (k - 64u) / 64u;
            if (path.extra_linked_segment_masks.size() <= word) {
              path.extra_linked_segment_masks.resize(word + 1, 0ULL);
            }
            path.extra_linked_segment_masks[word] |= (uint64_t{1} << ((k - 64u) % 64u));
          }
        }
      }
      path.lazy_eval_enabled = all_segs_lazy && has_any_stageable_beta;
      if (path.lazy_eval_enabled) {
        plan->has_lazy_paths = true;
        if (path.has_auto_focus) plan->auto_focus_paths.push_back(path_id);
        if (path.has_lock_on_active) plan->lock_on_active_paths.push_back(path_id);
      }

      plan->terminal_to_path[term] = path_id;
      plan->paths.push_back(std::move(path));
    } else if (sp->kind == NodeKind::QueryTerminal) {
      auto *qterm = static_cast<QueryTerminalNode *>(sp.get());
      uint32_t const path_id = static_cast<uint32_t>(plan->paths.size());
      PathPrototype path;
      path.path_id = path_id;
      path.query_terminal = qterm;
      path.is_query = true;
      path.segment_ids = collect_segments_for_terminal(qterm);
      path.is_direct_alpha_terminal = path.segment_ids.empty();

      bool all_segs_lazy = !path.segment_ids.empty();
      bool has_any_stageable_beta = false;
      for (size_t k = 0; k < path.segment_ids.size(); ++k) {
        auto &seg = plan->segments[path.segment_ids[k]];
        seg.path_indices.push_back(path_id);
        if (seg.contains_query_call) path.has_query_call = true;
        if (!seg.lazy_staging_supported) all_segs_lazy = false;
        for (auto *n : seg.nodes) {
          if (node_supports_right_staging(n->kind)) {
            has_any_stageable_beta = true;
          }
        }
        if (seg.all_linked_mask != 0) {
          if (k < 64u) {
            path.all_linked_segment_mask |= (uint64_t{1} << k);
          } else {
            size_t const word = (k - 64u) / 64u;
            if (path.extra_linked_segment_masks.size() <= word) {
              path.extra_linked_segment_masks.resize(word + 1, 0ULL);
            }
            path.extra_linked_segment_masks[word] |= (uint64_t{1} << ((k - 64u) % 64u));
          }
        }
      }
      path.lazy_eval_enabled = all_segs_lazy && has_any_stageable_beta;
      if (path.lazy_eval_enabled) {
        plan->has_lazy_paths = true;
      }

      plan->query_terminal_to_path[qterm] = path_id;
      plan->paths.push_back(std::move(path));
    }
  }

  // 5. Mark lazy_right_staging on each eligible Beta node whose ALL downstream paths are lazy.
  for (auto const &seg : plan->segments) {
    if (!seg.lazy_staging_supported || seg.path_indices.empty()) continue;
    bool all_paths_lazy = true;
    for (uint32_t pid : seg.path_indices) {
      if (!plan->paths[pid].lazy_eval_enabled) {
        all_paths_lazy = false;
        break;
      }
    }
    if (!all_paths_lazy) continue;
    for (auto *n : seg.nodes) {
      if (node_supports_right_staging(n->kind) && n->id >= 0 &&
          static_cast<size_t>(n->id) < plan->node_info.size()) {
        plan->node_info[static_cast<size_t>(n->id)].lazy_right_staging = true;
      }
    }
  }

  return plan;
}

} // namespace rulesforge
