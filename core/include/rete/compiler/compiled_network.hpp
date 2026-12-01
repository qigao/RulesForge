#ifndef COMPILED_NETWORK_HPP
#define COMPILED_NETWORK_HPP

#include "rete/compiler/rete_mir_plan.hpp"
#include "rete/nodes.hpp"
#include "expression_descriptor.hpp"
#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace detail {

// Structural hash for ParsedConstraint — avoids ostringstream overhead.
// Combines the fields that define alpha-node identity (field, op, literal/list).
inline size_t constraint_hash(ParsedConstraint const &c) {
  size_t h = 0;
  auto combine = [&](size_t v) { h ^= v + 0x9e3779b9 + (h << 6) + (h >> 2); };
  combine(std::hash<std::string>{}(c.left_field));
  combine(static_cast<size_t>(c.op));
  if (c.right_literal) {
    combine(ConstraintValueHasher{}(*c.right_literal));
  }
  if (c.right_value_list) {
    for (auto const &v : *c.right_value_list) {
      combine(ConstraintValueHasher{}(v));
    }
  }
  if (c.right_arith_program) {
    combine(c.right_arith_program->structural_hash());
  }
  if (c.left_binding) {
    combine(std::hash<std::string>{}(*c.left_binding));
  }
  return h;
}

struct AlphaCacheKey {
  int parent_id;
  size_t constraint_hash_val;
  ParsedConstraint const *constraint_ptr; // for equality check on collision

  bool operator==(AlphaCacheKey const &o) const {
    return parent_id == o.parent_id && constraint_hash_val == o.constraint_hash_val &&
           *constraint_ptr == *o.constraint_ptr;
  }
};

struct AlphaCacheHasher {
  size_t operator()(AlphaCacheKey const &k) const {
    size_t h = std::hash<int>{}(k.parent_id);
    h ^= k.constraint_hash_val + 0x9e3779b9 + (h << 6) + (h >> 2);
    return h;
  }
};

struct BetaCacheKey {
  NodeKind kind;
  std::vector<int> parent_ids;
  std::vector<ParsedConstraint> constraints;
  // Map comparison/hashing is expensive, but necessary for correctness.
  // Using a sorted vector of pairs might be faster for hashing/eq if map is small.
  // keys is sorted by assumption/construction if we convert map->vector?
  // For now, store the map.
  std::map<std::string, int> bindings;

  // Extra fields for HashedJoin
  std::string right_hash_field;
  std::pair<std::string, int> left_hash_info; // pair<name, depth>

  // EvalNode specific
  std::string eval_expr;
  std::map<std::string, std::string> eval_scalar_fields;

  bool operator==(BetaCacheKey const &o) const {
    return kind == o.kind && parent_ids == o.parent_ids && constraints == o.constraints &&
           bindings == o.bindings && right_hash_field == o.right_hash_field &&
           left_hash_info == o.left_hash_info && eval_expr == o.eval_expr &&
           eval_scalar_fields == o.eval_scalar_fields;
  }
};

struct BetaCacheHasher {
  size_t operator()(BetaCacheKey const &k) const {
    size_t h = std::hash<int>{}(static_cast<int>(k.kind));
    for (int pid : k.parent_ids) {
      h ^= std::hash<int>{}(pid) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    for (auto const &c : k.constraints) {
      h ^= detail::constraint_hash(c) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }

    // Order-independent hash for bindings map
    size_t map_h = 0;
    for (auto const &kv : k.bindings) {
      size_t entry = std::hash<std::string>{}(kv.first) ^ std::hash<int>{}(kv.second);
      // scramble
      entry = (entry ^ (entry >> 16)) * 0x45d9f3b;
      map_h ^= entry;
    }
    h ^= map_h + 0x9e3779b9 + (h << 6) + (h >> 2);

    if (!k.right_hash_field.empty()) {
      h ^= std::hash<std::string>{}(k.right_hash_field) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    if (!k.left_hash_info.first.empty()) {
      h ^= std::hash<std::string>{}(k.left_hash_info.first);
      h ^= std::hash<int>{}(k.left_hash_info.second);
    }
    if (!k.eval_expr.empty()) {
      h ^= std::hash<std::string>{}(k.eval_expr) + 0x9e3779b9 + (h << 6) + (h >> 2);
    }
    size_t scalar_h = 0;
    for (auto const &kv : k.eval_scalar_fields) {
      size_t entry =
          std::hash<std::string>{}(kv.first) ^ (std::hash<std::string>{}(kv.second) << 1);
      entry = (entry ^ (entry >> 16)) * 0x45d9f3b;
      scalar_h ^= entry;
    }
    h ^= scalar_h + 0x9e3779b9 + (h << 6) + (h >> 2);
    return h;
  }
};

} // namespace detail

struct CompiledNetwork {
  std::vector<std::shared_ptr<ReteNode>> all_nodes;
  std::vector<ReteNode *> node_index;
  std::vector<ReteNode *> beta_root_nodes; // Optimization: only iterate these for priming
  std::map<std::string, std::shared_ptr<ReteNode>> alpha_entry_points;
  std::map<std::string, std::map<std::string, std::shared_ptr<ReteNode>>> named_entry_points;
  std::map<std::string, std::shared_ptr<QueryTerminalNode>> query_nodes;
  std::map<std::string, std::shared_ptr<QueryInputNode>> parameterized_query_inputs;
  std::vector<QueryCallNode *> query_call_nodes;
  MemSlotCounts mem_slot_counts;
  int next_node_id = 0;
  std::vector<rulesforge::FactTypeLayout> fact_layouts;
  std::unordered_map<std::string, uint32_t> fact_type_to_layout;
  std::unique_ptr<rulesforge::ReteMirPlan> mir_plan_;

  rulesforge::FactTypeLayout const *layout_for_type(std::string const &type) const noexcept {
    auto it = fact_type_to_layout.find(type);
    return it != fact_type_to_layout.end() ? &fact_layouts[it->second] : nullptr;
  }

  CompiledNetwork() = default;

  ~CompiledNetwork() {
    alpha_cache_.clear();
    beta_cache_.clear();
    parameterized_query_inputs.clear();
    query_nodes.clear();
    query_call_nodes.clear();
    named_entry_points.clear();
    alpha_entry_points.clear();
    node_index.clear();
    all_nodes.clear();
    mir_plan_.reset();
  }

  void compile_mir_predicates() {
    mir_plan_ = rulesforge::ReteMirPlan::compile(*this);
  }

  CompiledNetwork(CompiledNetwork const &) = delete;
  CompiledNetwork &operator=(CompiledNetwork const &) = delete;
  CompiledNetwork(CompiledNetwork &&) = delete;
  CompiledNetwork &operator=(CompiledNetwork &&) = delete;

  std::string to_dot() const {
    std::ostringstream os;
    os << "digraph ReteNetwork {\n";
    for (auto const &node : all_nodes) {
      if (node) {
        node->print_node(os);
        os << "\n";
      }
    }
    for (auto const &node : all_nodes) {
      if (!node) {
        continue;
      }
      for (auto const &child_ref : node->get_children()) {
        auto child = child_ref.lock();
        if (child) {
          os << "  \"" << node->id << "\" -> \"" << child->id << "\";\n";
        }
      }
    }
    os << "}\n";
    return os.str();
  }

  template <typename T, typename... Args> std::shared_ptr<T> create_node(Args &&...args) {
    auto node = std::make_shared<T>(std::forward<Args>(args)...);
    node->id = next_node_id++;
    assign_mem_slot(*node);
    all_nodes.push_back(node);
    if (static_cast<size_t>(node->id) >= node_index.size()) {
      node_index.resize(static_cast<size_t>(node->id + 1), nullptr);
    }
    node_index[static_cast<size_t>(node->id)] = node.get();
    return node;
  }

  // Alpha node deduplication via structural hash — O(1) lookup
  std::shared_ptr<AlphaNode> find_or_create_alpha(
      std::shared_ptr<ReteNode> const &parent, ParsedConstraint const &constraint,
      std::optional<rulesforge::RuntimePredicateRef> runtime_predicate_ref = std::nullopt) {
    size_t ch = detail::constraint_hash(constraint);
    detail::AlphaCacheKey key{parent->id, ch, &constraint};
    auto it = alpha_cache_.find(key);
    if (it != alpha_cache_.end()) {
      return it->second;
    }
    auto node = create_node<AlphaNode>(constraint, runtime_predicate_ref);
    parent->add_child(node);
    // Store key with pointer to the node's own constraint (stable address)
    detail::AlphaCacheKey stored_key{parent->id, ch, &node->constraint};
    alpha_cache_[stored_key] = node;
    return node;
  }

  // Generic Beta Node Sharing
  template <typename NodeType, typename... Args>
  std::shared_ptr<ReteNode>
  find_or_create_beta_node(std::vector<std::shared_ptr<ReteNode>> const &parents,
                           detail::BetaCacheKey &&key, Args &&...args) {

    // key.kind must be set by the caller!
    key.parent_ids.reserve(parents.size());
    bool has_beta_parent = false;
    for (auto const &p : parents) {
      key.parent_ids.push_back(p->id);
      if (p->is_beta_node())
        has_beta_parent = true;
    }
    std::sort(key.parent_ids.begin(), key.parent_ids.end()); // Canonical order for set-parents

    auto it = beta_cache_.find(key);
    if (it != beta_cache_.end()) {
      return it->second;
    }

    auto node = create_node<NodeType>(std::forward<Args>(args)...);
    for (auto &p : parents) {
      p->add_child(node);
    }

    beta_cache_[std::move(key)] = node;

    if (!has_beta_parent) {
      beta_root_nodes.push_back(node.get());
    }
    return node;
  }

private:
  // Cache for alpha node sharing
  std::unordered_map<detail::AlphaCacheKey, std::shared_ptr<AlphaNode>, detail::AlphaCacheHasher>
      alpha_cache_;
  // Cache for beta node sharing
  std::unordered_map<detail::BetaCacheKey, std::shared_ptr<ReteNode>, detail::BetaCacheHasher>
      beta_cache_;

  void assign_mem_slot(ReteNode &node) {
    switch (node.kind) {
    case NodeKind::Alpha:
      break; // AlphaExit slots are assigned densely during compile_mir_predicates().
    case NodeKind::HashedJoin:
      node.mem_slot = mem_slot_counts.hashed_join++;
      break;
    case NodeKind::CrossProductJoin:
      node.mem_slot = mem_slot_counts.cross_product_join++;
      break;
    case NodeKind::Not:
    case NodeKind::Exists:
      node.mem_slot = mem_slot_counts.beta_condition++;
      break;
    case NodeKind::Accumulate:
      node.mem_slot = mem_slot_counts.accumulate++;
      break;
    case NodeKind::Terminal:
      node.mem_slot = mem_slot_counts.terminal++;
      break;
    case NodeKind::QueryTerminal:
      node.mem_slot = mem_slot_counts.query_terminal++;
      break;
    case NodeKind::QueryCall:
      node.mem_slot = mem_slot_counts.query_call++;
      break;
    case NodeKind::Eval:
      node.mem_slot = mem_slot_counts.eval++;
      break;
    case NodeKind::Unnest:
      node.mem_slot = mem_slot_counts.unnest++;
      break;
    case NodeKind::Window:
      node.mem_slot = mem_slot_counts.window++;
      break;
    default:
      break; // Alpha, EntryPoint, QueryInput don't need mem_slot
    }
  }
};

#endif // COMPILED_NETWORK_HPP
