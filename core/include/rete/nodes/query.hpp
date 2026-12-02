#ifndef RETE_NODE_QUERY_HPP
#define RETE_NODE_QUERY_HPP

#include "rete/nodes/base.hpp"
#include "rete/compiler/lhs_access_plan.hpp"
#include <span>

class TerminalNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::Terminal;
  TerminalNode() : ReteNode(NodeKind::Terminal) {}
  TerminalNode(ParsedRule const &rule, rulesforge::RhsBindingLayout bindings);
  void left_activate(StatefulSession &, Token const &) override;
  void left_activate_batch(StatefulSession &, std::vector<Token> &) override;

  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  void right_activate_direct(StatefulSession &session, Fact *fact, PropagationType p_type);
  void right_activate_direct_batch(StatefulSession &session, std::span<Fact *const> facts);
  void right_activate_direct_deferred(StatefulSession &session, Fact *fact, PropagationType p_type);
  void right_activate_direct_batch_deferred(StatefulSession &session, std::span<Fact *const> facts,
                                            PropagationType p_type);
  bool flush_pending(StatefulSession &session) override;

  void print_node(std::ostream &os) const override;

private:
  // Immutable config
  std::string rule_name;
  ParsedRule const *cached_rule_ =
      nullptr; // Cached pointer — avoids find_rule_by_name per activation
  rulesforge::RhsBindingLayout rhs_bindings_;
};

class QueryTerminalNode : public ReteNode {
public:
  struct Column {
    std::string name;
    int depth;
    std::string source_field;
    std::optional<ParsedField> scalar;
  };

  static constexpr NodeKind Kind = NodeKind::QueryTerminal;
  explicit QueryTerminalNode(std::vector<Column> columns);
  void left_activate(StatefulSession &, Token const &) override;
  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  std::map<TokenWME const *, Token> const &get_results(StatefulSession const& session) const;
  std::vector<Column> const& columns() const { return columns_; }
  void print_node(std::ostream &os) const override;

private:
  std::vector<Column> columns_;
};

class QueryInputNode : public ReteNode {
public:
  struct Parameter {
    std::string name;
    std::string fact_type;
    std::optional<ParsedField> scalar;
  };

  static constexpr NodeKind Kind = NodeKind::QueryInput;
  explicit QueryInputNode(std::vector<Parameter> parameters);
  void left_activate(StatefulSession &, Token const &) override;
  void right_activate(StatefulSession &, Fact *, PropagationType) override {}
  std::vector<Parameter> const& parameters() const { return parameters_; }
  void print_node(std::ostream &os) const override;

private:
  std::vector<Parameter> parameters_;
};

class QueryCallNode : public ReteNode {
public:
  using Argument = std::variant<int, rulesforge::LhsArgumentPlan>;
  static constexpr NodeKind Kind = NodeKind::QueryCall;
  QueryCallNode(std::string query_name, std::vector<Argument> arguments,
                std::vector<std::string> scalar_types);

  void left_activate(StatefulSession &session, Token const &token) override;
  void right_activate(StatefulSession &, Fact *, PropagationType) override {}
  void refresh(StatefulSession &session, Fact const* modified);
  void print_node(std::ostream &os) const override;

private:
  void update_rows(StatefulSession& session, Token const& token, Fact const* modified);

  std::string query_name_;
  std::vector<Argument> arguments_;
  std::vector<std::string> scalar_types_;
};

#endif // RETE_NODE_QUERY_HPP
