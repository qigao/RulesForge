#ifndef RETE_NODE_BASE_HPP
#define RETE_NODE_BASE_HPP

#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "model/parsed_rule.hpp"
#include "model/token.hpp"
#include "execution/runtime_predicate.hpp"
#include "execution/rfl_accumulators.hpp"
#include "rete/compiler/rete_mir_plan.hpp"
#include "rete/network_memory.hpp"

// Forward declarations
class StatefulSession;
struct Token;
struct Fact;
enum class PropagationType;
struct TokenWME;
class QueryInputNode;
// Forward declare all node types for friend declarations
class AlphaNode;
class EntryPointNode;
class HashedJoinNode;
class CrossProductJoinNode;
class NotNode;
class ExistsNode;
class AccumulateNode;
class UnnestNode;
class EvalNode;
class TerminalNode;
class QueryTerminalNode;
class QueryCallNode;

// Node kind tag for O(1) type checks — replaces dynamic_cast in hot paths
enum class NodeKind : uint8_t {
  Alpha,
  EntryPoint,
  HashedJoin,
  CrossProductJoin,
  Not,
  Exists,
  Accumulate,
  Unnest,
  Eval,
  Terminal,
  QueryTerminal,
  QueryInput,
  QueryCall,
  Window,
};

// --- BASE CLASS ---
class ReteNode : public std::enable_shared_from_this<ReteNode>
{
public:
  NodeKind const kind;
  virtual ~ReteNode() = default;

  bool is_beta_node() const {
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
        return true;
      default:
        return false;
    }
  }

  virtual void left_activate(StatefulSession& session,
                             Token const& token) = 0;

  // PHREAK: Batch left-activation for set-oriented propagation.
  virtual void left_activate_batch(StatefulSession& session,
                                   std::vector<Token>& tokens) {
    for (auto& token : tokens) {
      left_activate(session, token);
    }
  }

  virtual void right_activate(StatefulSession& session,
                              Fact* fact,
                              PropagationType p_type) = 0;

  // Batch right-activation: propagate a vector of facts in one pass.
  virtual void right_activate_batch(StatefulSession& session,
                                    std::vector<Fact*>& facts,
                                    PropagationType p_type) {
    for (auto* fact : facts) {
      right_activate(session, fact, p_type);
    }
  }

  // Deferred evaluation: queue facts for later processing.
  virtual void right_activate_deferred(StatefulSession& session,
                                       Fact* fact,
                                       PropagationType p_type) {
    right_activate(session, fact, p_type);
  }

  // Batch deferred: queue a vector of facts for later processing.
  virtual void right_activate_batch_deferred(StatefulSession& session,
                                             std::vector<Fact*>& facts,
                                             PropagationType p_type) {
    right_activate_batch(session, facts, p_type);
  }

  // Flush pending facts queued by deferred activation.
  // Returns true if any work was done.
  virtual bool flush_pending(StatefulSession& session) { return false; }
  void add_child(std::shared_ptr<ReteNode> const& child);
  virtual void print_node(std::ostream& os) const = 0;

  std::vector<std::weak_ptr<ReteNode>> const& get_children() const
  {
    return children;
  }

  std::vector<ReteNode*> const& get_children_raw() const noexcept
  {
    return children_raw;
  }

  std::vector<std::weak_ptr<ReteNode>> const& get_parents() const
  {
    return parents;
  }

  int id = -1;
  int mem_slot = -1;

protected:
  explicit ReteNode(NodeKind k) : kind(k) {}
  std::vector<std::weak_ptr<ReteNode>> children;
  std::vector<ReteNode*> children_raw;  // Cached raw pointers for hot-path traversal
  std::vector<std::weak_ptr<ReteNode>> parents;
};

class BetaConditionNode : public ReteNode
{
public:
  BetaConditionNode(NodeKind k) : ReteNode(k) {}
  BetaConditionNode(NodeKind k, std::vector<ParsedConstraint> const& joins,
                    std::map<std::string, int> const& bindings,
                    std::map<std::string, std::string> scalar_binding_fields = {},
                    std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates = {});
  void left_activate(StatefulSession& session,
                     Token const& token) override;
  void left_activate_batch(StatefulSession& session,
                           std::vector<Token>& tokens) override;
  void right_activate(StatefulSession& session,
                      Fact* fact,
                      PropagationType p_type) override;
  void right_activate_batch(StatefulSession& session,
                            std::vector<Fact*>& facts,
                            PropagationType p_type) override;
  void right_activate_deferred(StatefulSession& session,
                               Fact* fact,
                               PropagationType p_type) override;
  void right_activate_batch_deferred(StatefulSession& session,
                                     std::vector<Fact*>& facts,
                                     PropagationType p_type) override;
  bool flush_pending(StatefulSession& session) override;
  void set_fact_types(std::string const& right_type,
                      std::map<std::string, std::string> const& binding_types);

protected:
  virtual bool condition_passes(size_t match_count) const = 0;
  virtual bool was_passing(size_t old_match_count) const = 0;

  // Immutable config (set at build time)
  std::vector<ParsedConstraint> join_constraints;
  std::map<std::string, int> binding_to_token_idx;
  std::map<std::string, std::string> scalar_binding_to_field;
  std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates;
  std::optional<rulesforge::LhsFieldAccess> left_hash_key_;
  rulesforge::LhsFieldAccess right_hash_key_;
  std::string right_fact_type_;
  std::map<std::string, std::string> binding_to_fact_type_;
  bool fact_types_initialized_ = false;
  bool pure_single_eq_hash_ = false;
  int32_t left_hash_slot_ = -1;
  int32_t right_hash_slot_ = -1;
  rulesforge::RetePredicateProgram join_program_;

  friend class rulesforge::ReteMirPlan;

private:
  struct HashKeyLookup {
    enum class Kind : uint8_t { Missing, Int64, General };
    Kind kind = Kind::Missing;
    int64_t i64 = 0;
    ConstraintValue const* ptr = nullptr;
    std::optional<ConstraintValue> owned;

    ConstraintValue const* value_ptr() const noexcept {
      return ptr ? ptr : (owned ? &*owned : nullptr);
    }
  };

  bool check_join(StatefulSession const& session, Token const& token, Fact const& fact) const;
  HashKeyLookup lookup_hash_key(StatefulSession const& session, Token const& token) const;
  HashKeyLookup lookup_hash_key(StatefulSession const& session, Fact const* fact) const;
  void propagate_condition_transition(StatefulSession& session,
                                      TokenWME const* wme,
                                      size_t old_match_count,
                                      size_t new_match_count);
};

// =========================================================================
// === JOIN NODE FAMILY ====================================================
// =========================================================================

class BaseJoinNode : public ReteNode
{
public:
  BaseJoinNode(NodeKind k, std::vector<ParsedConstraint> joins,
               std::map<std::string, int> bindings,
               std::map<std::string, std::string> scalar_binding_fields = {},
               std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates = {});
  void left_activate(StatefulSession& session,
                     Token const& token) override = 0;
  void right_activate(StatefulSession& session,
                      Fact* fact,
                      PropagationType p_type) override = 0;
  void set_fact_types(std::string const& right_type,
                      std::map<std::string, std::string> const& binding_types);
  bool is_unconstrained() const noexcept { return join_constraints_.empty(); }

protected:
  using ChildMap = std::unordered_map<TokenWME const*,
      std::vector<TokenWME const*>>;

  void propagate_assert(StatefulSession& session,
                        Token const& token,
                        Fact* fact,
                        ChildMap& left_to_children);
  void propagate_retract(StatefulSession& session,
                         TokenWME const* wme,
                         Fact* fact,
                         ChildMap& left_to_children);

  bool check_join(StatefulSession const& session, Token const& token, Fact const& fact) const;

  // Immutable config
  std::vector<ParsedConstraint> join_constraints_;
  std::map<std::string, int> binding_to_token_idx_;
  std::map<std::string, std::string> scalar_binding_to_field_;
  std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_;
  std::string right_fact_type_;
  std::map<std::string, std::string> binding_to_fact_type_;
  bool fact_types_initialized_ = false;
  rulesforge::RetePredicateProgram join_program_;

  friend class rulesforge::ReteMirPlan;
};

#endif  // RETE_NODE_BASE_HPP
