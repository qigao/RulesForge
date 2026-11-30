#ifndef RETE_NODE_QUERY_HPP
#define RETE_NODE_QUERY_HPP

#include "rete/nodes/base.hpp"
#include <span>

class TerminalNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::Terminal;
  TerminalNode() : ReteNode(NodeKind::Terminal) {}
  TerminalNode(ParsedRule const &rule, std::map<std::string, int> bindings);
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
  std::map<std::string, int> binding_to_token_idx;
};

class QueryTerminalNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::QueryTerminal;
  QueryTerminalNode() : ReteNode(NodeKind::QueryTerminal) {}
  explicit QueryTerminalNode(std::map<std::string, int> bindings);
  void left_activate(StatefulSession &, Token const &) override;

  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  std::map<TokenWME const *, Token> const &get_results(StatefulSession &session);
  void clear_results(StatefulSession &session);
  void set_bindings(std::map<std::string, int> const &bindings);

  std::map<std::string, int> const &get_bindings() const { return binding_to_token_idx; }

  void print_node(std::ostream &os) const override;

private:
  // Immutable config
  std::map<std::string, int> binding_to_token_idx;
};

class QueryInputNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::QueryInput;
  QueryInputNode() : ReteNode(NodeKind::QueryInput) {}
  explicit QueryInputNode(std::shared_ptr<QueryTerminalNode> terminal_node);

  void left_activate(StatefulSession &, Token const &) override {}

  void right_activate(StatefulSession &, Fact *, PropagationType) override {}

  void execute(StatefulSession &session, std::vector<Fact *> const &args);
  void print_node(std::ostream &os) const override;
  friend class KnowledgeBase;

private:
  std::weak_ptr<QueryTerminalNode> terminal_node;
};

class QueryCallNode : public ReteNode {
public:
  static constexpr NodeKind Kind = NodeKind::QueryCall;
  QueryCallNode() : ReteNode(NodeKind::QueryCall) {}
  QueryCallNode(ParsedQueryCall call, std::map<std::string, int> bindings,
                std::vector<std::string> output_bindings);

  void left_activate(StatefulSession &session, Token const &token) override;
  void right_activate(StatefulSession &, Fact *, PropagationType) override {}
  void refresh(StatefulSession &session);
  void print_node(std::ostream &os) const override;

private:
  std::vector<TokenWME const *> project_query_results(StatefulSession &session,
                                                      Token const &token) const;

  ParsedQueryCall call_;
  std::map<std::string, int> binding_to_token_idx_;
  std::vector<std::string> output_bindings_;
};

#endif // RETE_NODE_QUERY_HPP
