#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "rete/compiler/beta_builder.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/nodes.hpp"
#include "rete/detail/evaluation.hpp"

#include <algorithm>
#include <regex>
#include <unordered_map>

using namespace rulesforge;

namespace {
void collect_leaf_constraints(ConstraintNode const* node, std::vector<ParsedConstraint>& out) {
    if (!node) return;
    if (node->type == NodeType::LEAF) {
        out.push_back(node->constraint);
        return;
    }
    for (auto const& child : node->children) {
        collect_leaf_constraints(child.get(), out);
    }
}

void append_predicate_shape(std::vector<std::size_t>& shape, ConstraintNode const* node) {
    if (!node) return;
    shape.push_back(static_cast<std::size_t>(node->type));
    shape.push_back(node->children.size());
    for (auto const& child : node->children) append_predicate_shape(shape, child.get());
}

bool contains_disjunction(ConstraintNode const* node) {
    if (!node) return false;
    if (node->type == NodeType::OR) return true;
    return std::any_of(node->children.begin(),node->children.end(),
        [](auto const& child){return contains_disjunction(child.get());});
}

void validate_constraint_compile_time(ParsedConstraint const& constraint) {
    if ((constraint.op == CompareOp::Matches || constraint.op == CompareOp::NotMatches)
        && constraint.right_literal
        && std::holds_alternative<std::string>(*constraint.right_literal)) {
        std::regex re(std::get<std::string>(*constraint.right_literal));
        (void)re;
    }
}

void validate_constraints_compile_time(std::vector<ParsedConstraint> const& constraints) {
    for (auto const& constraint : constraints) {
        validate_constraint_compile_time(constraint);
    }
}
} // namespace

BetaNetworkBuilder::BetaNetworkBuilder(CompiledNetwork& network, KnowledgeBase const& kb,
                                       std::vector<ParsedPattern> const& patterns,
                                       std::size_t parameter_count)
    : network_(network), kb_(kb), patterns_(patterns), parameter_count_(parameter_count) {}

LhsBindingSlot const& BetaNetworkBuilder::binding_slot(BindingId id) const {
    return binding_slots_.at(id);
}

rulesforge::RhsBindingLayout BetaNetworkBuilder::get_rhs_bindings(
    std::vector<rulesforge::BindingId> const& declarations) const {
    rulesforge::RhsBindingLayout result;
    result.reserve(declarations.size());
    for (auto id : declarations) {
        auto const& slot = binding_slots_.at(id);
        result.push_back({slot.depth, slot.field});
    }
    return result;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::build(std::shared_ptr<ReteNode> input) {
    last_node_ = std::move(input);
    binding_slots_.clear();
    int pattern_depth = 0;

    for (size_t i = 0; i < patterns_.size(); ++i) {
        ParsedPattern& pattern = patterns_[i];

        if (i < parameter_count_) {
            logd("  -> Processing query parameter pattern {}/{} at depth {}", i, parameter_count_, pattern_depth);
            register_binding(pattern.binding_id, pattern.binding, pattern.fact_type, pattern_depth,
                             pattern.binding_field);
            pattern_depth++;
            continue;
        }

        logd("  -> Processing pattern {} at depth {}", i, pattern_depth);
        bool adds_fact_to_token =
            pattern.type == PatternType::STANDARD ||
            std::holds_alternative<ParsedAccumulate>(pattern.source) ||
            std::holds_alternative<ParsedUnnest>(pattern.source);
        if (!pattern.binding.empty()) {
            if (!adds_fact_to_token) {
                throw std::runtime_error("pattern binding is only supported for fact-producing patterns");
            }
            register_binding(pattern.binding_id, pattern.binding, pattern.fact_type, pattern_depth);
        }

        if (pattern.constraint_root) {
            collect_inline_bindings(pattern.constraint_root.get(), pattern_depth, pattern.fact_type);
        }

        std::shared_ptr<ReteNode> current_node = create_node_for_pattern(pattern);

        if (current_node) { last_node_ = current_node; }

        if (auto const* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
            for (auto const& output : query_call->projections) {
                register_binding(output.id, output.name, output.fact_type, pattern_depth, output.field);
                ++pattern_depth;
            }
        }

        if (adds_fact_to_token) {
            logd("    -> Pattern adds fact to token, incrementing depth to {}", pattern_depth + 1);
            pattern_depth++;
        }
    }

    logd("BetaNetworkBuilder::build finished. Last node ID: {}", last_node_ ? last_node_->id : -1);
    return last_node_;
}

std::vector<std::shared_ptr<ReteNode>>
BetaNetworkBuilder::build_alpha_chain(ConstraintNode const* node,
                                      std::string const& /*fact_type*/,
                                      std::vector<std::shared_ptr<ReteNode>> parent_tails) {
    if (!node || node->children.empty()) { return parent_tails; }

    std::vector<std::shared_ptr<ReteNode>> current_tails = parent_tails;
    for (auto const& constraint_leaf : node->children) {
        validate_constraint_compile_time(constraint_leaf->constraint);
        auto alpha_node = network_.find_or_create_alpha(
            current_tails[0],
            constraint_leaf->constraint,
            std::nullopt);
        current_tails = {alpha_node};
    }

    return current_tails;
}

void BetaNetworkBuilder::register_binding(BindingId id, std::string const& name,
                                         std::string const& fact_type, int depth,
                                         std::string const& field) {
    if (id == invalid_binding_id)
        throw std::logic_error("Unbound LHS declaration: " + name);
    if (!binding_slots_.emplace(id, LhsBindingSlot{depth, field, fact_type}).second)
        throw std::logic_error("Duplicate LHS declaration identity: " + name);
}

void BetaNetworkBuilder::collect_inline_bindings(ConstraintNode const* node, int depth, std::string const& fact_type) {
    if (!node) return;
    if (node->type == NodeType::LEAF && node->constraint.field_binding) {
        register_binding(node->constraint.field_binding_id, *node->constraint.field_binding,
                         fact_type, depth, node->constraint.left_field);
    }
    for (auto const& child : node->children) { collect_inline_bindings(child.get(), depth, fact_type); }
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_node_for_pattern(ParsedPattern& pattern) {
    logd("Entering BetaNetworkBuilder::create_node_for_pattern for pattern type: {}, fact_type: {}",
              ENUM_NAME(pattern.type), pattern.fact_type);

    if (pattern.type == PatternType::EVAL) {
        logd("Creating EvalNode");
        return create_eval_node(pattern);
    }
    if (auto* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
        return create_query_call_node(pattern, *query_call);
    }
    if (std::holds_alternative<ParsedUnnest>(pattern.source)) {
        auto& un_source = std::get<ParsedUnnest>(pattern.source);
        return create_unnest_node(pattern, un_source);
    }

    std::vector<ParsedConstraint> join_constraints;
    std::vector<std::shared_ptr<ReteNode>> alpha_tails;

    ParsedPattern* pattern_for_alpha = nullptr;
    ConstraintNode const* predicate_tree = nullptr;
    if (pattern.type == PatternType::STANDARD) {
        pattern_for_alpha = &pattern;
    } else if (pattern.type == PatternType::NOT || pattern.type == PatternType::EXISTS) {
        if (!pattern.nested_patterns.empty()) { pattern_for_alpha = &pattern.nested_patterns.front(); }
    }

    if (auto* acc_source_ptr = std::get_if<ParsedAccumulate>(&pattern.source)) {
        if (acc_source_ptr->source_pattern) { pattern_for_alpha = acc_source_ptr->source_pattern.get(); }
    }

    if (pattern_for_alpha && !pattern_for_alpha->fact_type.empty()) {
        std::string const* entry_point_name = std::get_if<std::string>(&pattern_for_alpha->source);

        std::shared_ptr<ReteNode> entry;
        if (entry_point_name && !entry_point_name->empty()) {
            auto& named_entry = network_.named_entry_points[*entry_point_name][pattern_for_alpha->fact_type];
            if (!named_entry) {
                named_entry = network_.create_node<EntryPointNode>();
                logd("  -> Created new named EntryPointNode (ID {}) for type '{}' in entry-point '{}'",
                     named_entry->id, pattern_for_alpha->fact_type, *entry_point_name);
            }
            entry = named_entry;
        } else {
            auto& default_entry = network_.alpha_entry_points[pattern_for_alpha->fact_type];
            if (!default_entry) {
                default_entry = network_.create_node<EntryPointNode>();
                logd("  -> Created new EntryPointNode (ID {}) for type '{}'", default_entry->id, pattern_for_alpha->fact_type);
            }
            entry = default_entry;
        }
        std::unique_ptr<ConstraintNode> alpha_root;
        if (contains_disjunction(pattern_for_alpha->constraint_root.get())) {
            // OR must be evaluated as a complete predicate for each tuple.
            predicate_tree = pattern_for_alpha->constraint_root.get();
            collect_leaf_constraints(predicate_tree, join_constraints);
        } else {
            alpha_root = kb_.partition_and_get_alpha_root(*pattern_for_alpha, join_constraints);
        }
        alpha_tails = build_alpha_chain(alpha_root.get(), pattern_for_alpha->fact_type, {entry});

        if (pattern_for_alpha->window_info.has_value()) {
            std::vector<std::shared_ptr<ReteNode>> new_tails;
            for (auto& tail : alpha_tails) {
                auto window_node = network_.create_node<WindowNode>(*pattern_for_alpha->window_info);
                tail->add_child(window_node);
                new_tails.push_back(window_node);
            }
            alpha_tails = new_tails;
            logd("  -> Attached WindowNode to {} alpha tail(s)", new_tails.size());
        }
    }

    if (std::holds_alternative<ParsedAccumulate>(pattern.source)) {
        auto& acc_source = std::get<ParsedAccumulate>(pattern.source);
        return create_accumulate_node(pattern, acc_source, alpha_tails, join_constraints);
    }
    std::string const join_fact_type = pattern_for_alpha ? pattern_for_alpha->fact_type : pattern.fact_type;
    if (pattern.type == PatternType::FORALL) {
        throw std::logic_error("Unexpanded FORALL pattern reached RETE compiler");
    }
    if (pattern.type == PatternType::NOT) { return create_negative_node(predicate_tree, join_fact_type, alpha_tails, join_constraints); }
    if (pattern.type == PatternType::EXISTS) { return create_existential_node(predicate_tree, join_fact_type, alpha_tails, join_constraints); }

    return create_standard_node(predicate_tree, join_fact_type, alpha_tails, join_constraints);
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_standard_node(ConstraintNode const* predicate_tree,
                                         std::string const& fact_type,
                                         std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                         std::vector<ParsedConstraint> const& join_constraints) {

    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    std::shared_ptr<BaseJoinNode> join_node;
    validate_constraints_compile_time(join_constraints);
    std::vector<std::optional<rulesforge::RuntimePredicateRef>> const runtime_predicates;

    if (!last_node_ || predicate_tree) {
        detail::BetaCacheKey key;
        key.kind = NodeKind::CrossProductJoin;
        key.constraints = join_constraints;
        append_predicate_shape(key.predicate_shape, predicate_tree);
        key.right_fact_type = fact_type;
        key.accesses = rete_detail::predicate_accesses(join_constraints, binding_slots_);

        logd("  -> Creating/Sharing initial CrossProductJoinNode with {} join constraints", join_constraints.size());
        join_node = std::static_pointer_cast<BaseJoinNode>(
            network_.find_or_create_beta_node<CrossProductJoinNode>(parents, std::move(key),
                join_constraints, binding_slots_, runtime_predicates)
        );
        join_node->set_fact_type(fact_type);
        if (predicate_tree) join_node->set_predicate_tree(*predicate_tree);
        return join_node;
    }

    std::optional<LhsFieldAccess> left_hash_key;
    std::optional<LhsFieldAccess> right_hash_key;
    for (auto const& join : join_constraints) {
        if (!join.negated && join.op == CompareOp::EQ && join.right_bound_field &&
            join.right_bound_field->declaration_id) {
            left_hash_key = rete_detail::lower_lhs_field(*join.right_bound_field, binding_slots_);
            right_hash_key = rete_detail::make_lhs_field_access(std::nullopt, join.left_field);
            break;
        }
    }

    if (left_hash_key && right_hash_key) {
        logd("  -> Creating/Sharing HashedJoinNode with {} join constraints, left_hash: {}.{}, right_hash: {}",
                  join_constraints.size(), *left_hash_key->token_depth, left_hash_key->field, right_hash_key->field);

        detail::BetaCacheKey key;
        key.kind = NodeKind::HashedJoin;
        key.constraints = join_constraints;
        key.right_fact_type = fact_type;
        key.accesses = rete_detail::predicate_accesses(join_constraints, binding_slots_);

        join_node = std::static_pointer_cast<BaseJoinNode>(
            network_.find_or_create_beta_node<HashedJoinNode>(parents, std::move(key),
                join_constraints, binding_slots_, runtime_predicates,
                *left_hash_key, *right_hash_key)
        );
    } else {
        logd("  -> Creating/Sharing CrossProductJoinNode with {} join constraints", join_constraints.size());

        detail::BetaCacheKey key;
        key.kind = NodeKind::CrossProductJoin;
        key.constraints = join_constraints;
        key.right_fact_type = fact_type;
        key.accesses = rete_detail::predicate_accesses(join_constraints, binding_slots_);

        join_node = std::static_pointer_cast<BaseJoinNode>(
             network_.find_or_create_beta_node<CrossProductJoinNode>(parents, std::move(key),
                 join_constraints, binding_slots_, runtime_predicates)
        );
    }

    join_node->set_fact_type(fact_type);
    return join_node;
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_negative_node(ConstraintNode const* predicate_tree,
                                         std::string const& fact_type,
                                         std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                         std::vector<ParsedConstraint> const& join_constraints) {
    logd("  -> Creating/Sharing NotNode with {} join constraints", join_constraints.size());
    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Not;
    key.constraints = join_constraints;
    append_predicate_shape(key.predicate_shape, predicate_tree);
    key.right_fact_type = fact_type;
        key.accesses = rete_detail::predicate_accesses(join_constraints, binding_slots_);

    validate_constraints_compile_time(join_constraints);
    auto node = network_.find_or_create_beta_node<NotNode>(
        parents,
        std::move(key),
        join_constraints,
        binding_slots_,
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    auto& condition = static_cast<BetaConditionNode&>(*node);
    condition.set_fact_type(fact_type);
    if (predicate_tree) condition.set_predicate_tree(*predicate_tree);
    return node;
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_existential_node(ConstraintNode const* predicate_tree,
                                            std::string const& fact_type,
                                            std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                            std::vector<ParsedConstraint> const& join_constraints) {
    logd("  -> Creating/Sharing ExistsNode with {} join constraints", join_constraints.size());
    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Exists;
    key.constraints = join_constraints;
    append_predicate_shape(key.predicate_shape, predicate_tree);
    key.right_fact_type = fact_type;
        key.accesses = rete_detail::predicate_accesses(join_constraints, binding_slots_);

    validate_constraints_compile_time(join_constraints);
    auto node = network_.find_or_create_beta_node<ExistsNode>(
        parents,
        std::move(key),
        join_constraints,
        binding_slots_,
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    auto& condition = static_cast<BetaConditionNode&>(*node);
    condition.set_fact_type(fact_type);
    if (predicate_tree) condition.set_predicate_tree(*predicate_tree);
    return node;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_eval_node(ParsedPattern& p) {
    std::vector<std::shared_ptr<ReteNode>> parents;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Eval;
    key.eval_expr = p.eval->source;
    key.accesses = rete_detail::eval_accesses(*p.eval, binding_slots_);

    auto node = network_.find_or_create_beta_node<EvalNode>(
        parents, std::move(key), *p.eval, binding_slots_);
    logd("  -> Created/Shared EvalNode (ID: {}), code: '{}'", node->id, p.eval->source);
    return node;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_query_call_node(ParsedPattern& p, ParsedQueryCall& call) {
    if (!p.binding.empty()) {
        throw std::runtime_error("query call row binding is not supported; use the query result pattern bindings");
    }
    std::vector<QueryCallNode::Argument> arguments;
    arguments.reserve(call.inputs.size());
    for (std::size_t i = 0; i < call.inputs.size(); ++i) {
        if (auto fact = call.fact_inputs.at(i)) {
            arguments.emplace_back(binding_slot(*fact).depth);
        } else {
            arguments.emplace_back(rete_detail::lower_lhs_argument(call.inputs[i], binding_slots_));
        }
    }
    std::vector<std::string> scalar_types;
    scalar_types.reserve(call.projections.size());
    for (auto const& output : call.projections)
        scalar_types.push_back(output.field.empty() ? std::string{} : output.fact_type);
    auto node = network_.create_node<QueryCallNode>(
        call.query_name, std::move(arguments), std::move(scalar_types));
    network_.query_call_nodes.push_back(static_cast<QueryCallNode*>(node.get()));

    if (last_node_) {
        last_node_->add_child(node);
    } else {
        network_.beta_root_nodes.push_back(node.get());
    }

    logd("  -> Created QueryCallNode (ID: {}) for query '{}'", node->id, call.query_name);
    return node;
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_accumulate_node(ParsedPattern& p, ParsedAccumulate& acc,
                                           std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                           std::vector<ParsedConstraint> const& join_constraints) {
    logd("  -> Creating AccumulateNode: function '{}', result type '{}'", acc.function, p.fact_type);
    auto const* prototype = kb_.get_accumulator_registry().get_prototype(acc.function);
    if (!prototype) throw std::runtime_error("Unknown accumulate function: " + acc.function);
    std::vector<ParsedConstraint> result_constraints;
    collect_leaf_constraints(p.constraint_root.get(), result_constraints);
    validate_constraints_compile_time(result_constraints);
    std::unique_ptr<ConstraintNode> source_root;
    if (acc.source_pattern && contains_disjunction(acc.source_pattern->constraint_root.get())) {
        source_root = std::make_unique<ConstraintNode>(*acc.source_pattern->constraint_root);
        validate_constraints_compile_time(join_constraints);
    }
    std::string const source_fact_type = acc.source_pattern ? acc.source_pattern->fact_type : std::string{};
    auto node =
        network_.create_node<AccumulateNode>(prototype, std::move(acc), p.fact_type, binding_slots_,
            join_constraints,
            p.constraint_root ? std::make_unique<ConstraintNode>(*p.constraint_root) : nullptr,
            std::move(result_constraints), std::vector<std::optional<rulesforge::RuntimePredicateRef>>{},
            std::move(source_root), std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    node->set_fact_type(source_fact_type);

    if (last_node_) {
        logd("    -> Attaching AccumulateNode ID {} to previous node ID {}", node->id, last_node_->id);
        last_node_->add_child(node);
    } else {
        network_.beta_root_nodes.push_back(node.get());
        logd("    -> AccumulateNode ID {} has no beta parent, added to beta_root_nodes", node->id);
    }

    for (auto& tail : alpha_tails) {
        logd("    -> Attaching AccumulateNode ID {} to alpha tail node ID {}", node->id, tail->id);
        tail->add_child(node);
    }
    return node;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_unnest_node(ParsedPattern& p, ParsedUnnest& un) {
    logd("  -> Creating UnnestNode from source binding '{}.{}'", un.source_binding, un.source_field);
    std::vector<ParsedConstraint> constraints;
    collect_leaf_constraints(p.constraint_root.get(), constraints);
    validate_constraints_compile_time(constraints);

    auto node = network_.create_node<UnnestNode>(
        rete_detail::make_lhs_field_access(binding_slots_.at(un.source_id).depth, un.source_field),
        p.fact_type,
        binding_slots_,
        std::move(constraints),
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});

    if (p.constraint_root) node->set_predicate_tree(*p.constraint_root);
    if (last_node_) {
        logd("    -> Attaching UnnestNode ID {} to previous node ID {}", node->id, last_node_->id);
        last_node_->add_child(node);
    }
    return node;
}
