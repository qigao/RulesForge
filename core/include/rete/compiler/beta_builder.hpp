#ifndef BETA_BUILDER_HPP
#define BETA_BUILDER_HPP

#include "model/parsed_rule.hpp"
#include "model/rule_bindings.hpp"

#include <memory>
#include <string>
#include <vector>

struct CompiledNetwork;
class KnowledgeBase;
class ReteNode;

class BetaNetworkBuilder {
public:
  BetaNetworkBuilder(CompiledNetwork &network, KnowledgeBase const &kb,
                     std::vector<ParsedPattern> const &patterns, std::size_t parameter_count = 0);

  std::shared_ptr<ReteNode> build(std::shared_ptr<ReteNode> input = {});
  rulesforge::LhsBindingSlot const& binding_slot(rulesforge::BindingId id) const;
  rulesforge::RhsBindingLayout get_rhs_bindings(std::vector<rulesforge::BindingId> const& declarations) const;

private:
  std::shared_ptr<ReteNode> create_node_for_pattern(ParsedPattern &pattern);
  std::shared_ptr<ReteNode> create_standard_node(ConstraintNode const* predicate_tree, std::string const &fact_type,
                                                 std::vector<std::shared_ptr<ReteNode>> const &,
                                                 std::vector<ParsedConstraint> const &);
  std::shared_ptr<ReteNode> create_eval_node(ParsedPattern &);
  std::shared_ptr<ReteNode> create_query_call_node(ParsedPattern &, ParsedQueryCall &);
  std::shared_ptr<ReteNode> create_accumulate_node(ParsedPattern &, ParsedAccumulate &,
                                                   std::vector<std::shared_ptr<ReteNode>> const &,
                                                   std::vector<ParsedConstraint> const &);
  std::shared_ptr<ReteNode> create_unnest_node(ParsedPattern &, ParsedUnnest &);
  std::shared_ptr<ReteNode> create_negative_node(ConstraintNode const*, std::string const &fact_type,
                                                 std::vector<std::shared_ptr<ReteNode>> const &,
                                                 std::vector<ParsedConstraint> const &);
  std::shared_ptr<ReteNode> create_existential_node(ConstraintNode const*, std::string const &fact_type,
                                                    std::vector<std::shared_ptr<ReteNode>> const &,
                                                    std::vector<ParsedConstraint> const &);

  std::vector<std::shared_ptr<ReteNode>>
  build_alpha_chain(ConstraintNode const *node, std::string const &fact_type,
                    std::vector<std::shared_ptr<ReteNode>> parent_tails);

  void collect_inline_bindings(ConstraintNode const *node, int depth, std::string const &fact_type);
  void register_binding(rulesforge::BindingId id, std::string const& name,
                        std::string const& fact_type, int depth,
                        std::string const& field = {});

  CompiledNetwork &network_;
  KnowledgeBase const &kb_;
  std::vector<ParsedPattern> patterns_;
  std::size_t parameter_count_;
  std::shared_ptr<ReteNode> last_node_;
  rulesforge::LhsBindingLayout binding_slots_;
};

#endif // BETA_BUILDER_HPP
