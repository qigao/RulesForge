#ifndef RETE_NODE_TRANSFORM_HPP
#define RETE_NODE_TRANSFORM_HPP

#include "rete/nodes/base.hpp"

class AccumulateNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::Accumulate;
  AccumulateNode() : ReteNode(NodeKind::Accumulate) {}
  AccumulateNode(
      IAccumulator const *prototype, ParsedAccumulate &&, std::string res_fact_type,
      std::map<std::string, int> bindings, std::vector<ParsedConstraint> joins,
      std::map<std::string, std::string> scalar_fields, std::unique_ptr<ConstraintNode> result_root,
      std::vector<ParsedConstraint> result_constraints,
      std::vector<std::optional<rulesforge::RuntimePredicateRef>> result_predicates,
      std::unique_ptr<ConstraintNode> source_root = nullptr,
      std::vector<std::optional<rulesforge::RuntimePredicateRef>> source_predicates = {});
  void left_activate(StatefulSession &, Token const &) override;
  void right_activate(StatefulSession &, Fact *, PropagationType) override;
  void right_activate_batch(StatefulSession &, std::vector<Fact *> &, PropagationType) override;
  void right_activate_deferred(StatefulSession &, Fact *, PropagationType) override;
  void right_activate_batch_deferred(StatefulSession &, std::vector<Fact *> &,
                                     PropagationType) override;
  bool flush_pending(StatefulSession &) override;
  void print_node(std::ostream &os) const override;
  void set_fact_types(std::string const &source_type,
                      std::map<std::string, std::string> const &binding_types) {
    source_fact_type_ = source_type;
    binding_to_fact_type_ = binding_types;
  }
  friend class KnowledgeBase;
  friend class rulesforge::ReteMirPlan;

private:
  bool check_source(StatefulSession &, Token const &, Fact const &) const;
  void update_and_propagate_result(StatefulSession &session,
                                   NetworkMemory::AccumulateMem::LeftMemoryItem &item);

  // Immutable config
  IAccumulator const *accumulator_prototype = nullptr;
  ParsedAccumulate info;
  std::string result_fact_type;
  std::string source_fact_type_;
  std::map<std::string, int> binding_to_token_idx;
  std::map<std::string, std::string> binding_to_fact_type_;
  std::vector<ParsedConstraint> join_constraints;
  std::map<std::string, std::string> scalar_binding_fields;
  std::unique_ptr<ConstraintNode> result_root;
  std::vector<ParsedConstraint> result_constraints;
  std::vector<std::optional<rulesforge::RuntimePredicateRef>> result_predicates;
  std::unique_ptr<ConstraintNode> source_root;
  std::vector<std::optional<rulesforge::RuntimePredicateRef>> source_predicates;
  rulesforge::RetePredicateProgram source_program_;
  rulesforge::RetePredicateProgram result_program_;
};

class UnnestNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::Unnest;
  UnnestNode() : ReteNode(NodeKind::Unnest) {}
  UnnestNode(ParsedUnnest const &, std::string target_fact_type, std::map<std::string, int> const &,
             std::vector<ParsedConstraint> constraints,
             std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates);
  void left_activate(StatefulSession &, Token const &) override;

  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  void print_node(std::ostream &os) const override;
  void set_fact_types(std::map<std::string, std::string> const &binding_types) {
    binding_to_fact_type_ = binding_types;
  }
  friend class rulesforge::ReteMirPlan;

private:
  // Immutable config
  ParsedUnnest info;
  std::string target_fact_type_;
  std::map<std::string, int> binding_to_token_idx;
  std::map<std::string, std::string> binding_to_fact_type_;
  std::vector<ParsedConstraint> constraints_;
  std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates_;
  rulesforge::RetePredicateProgram unnest_program_;
};

class EvalNode : public ReteNode {
public:
  struct EvalRuntimeArgument {
    enum class Kind : uint8_t {
      Variable,
      Literal,
      NumericExpression,
    };

    Kind kind = Kind::Variable;
    std::string text;
    ConstraintValue literal = NilValue{};
    std::size_t expression_id = 0;
    std::shared_ptr<rulesforge::ExpressionDescriptor> program;
  };

  static constexpr NodeKind Kind = NodeKind::Eval;
  EvalNode() : ReteNode(NodeKind::Eval) {}
  EvalNode(std::string expression, std::map<std::string, int> bindings,
           std::map<std::string, std::string> scalar_binding_fields,
           std::optional<rulesforge::RuntimePredicateRef> eval_runtime_predicate = std::nullopt,
           std::vector<std::string> eval_runtime_variables = {},
           std::vector<EvalRuntimeArgument> runtime_arguments = {});
  void left_activate(StatefulSession &session, Token const &token) override;

  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  void print_node(std::ostream &os) const override;

private:
  struct EvalResolvedVar {
    int token_depth = -1;
    std::string field_name;
    bool use_fact_id = false;
  };

  // Immutable config
  std::string expression;
  std::shared_ptr<rulesforge::ExpressionDescriptor> expression_program_;
  std::map<std::string, int> binding_to_token_idx;
  std::map<std::string, std::string> scalar_binding_to_field;
  std::unordered_map<std::string, EvalResolvedVar> resolved_vars_;
  std::optional<rulesforge::RuntimePredicateRef> eval_runtime_predicate_;
  std::vector<std::string> eval_runtime_variables_;
  std::vector<EvalRuntimeArgument> runtime_arguments_;
};

class WindowNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::Window;
  WindowNode() : ReteNode(NodeKind::Window) {}
  WindowNode(ParsedWindow const &window_info);

  void left_activate(StatefulSession &, Token const &) override {}

  void right_activate(StatefulSession &session, Fact *fact, PropagationType p_type) override;

  std::size_t evaluate_expiration(StatefulSession &session);

  void print_node(std::ostream &os) const override;

private:
  // Immutable config
  ParsedWindow info;
};

#endif // RETE_NODE_TRANSFORM_HPP
