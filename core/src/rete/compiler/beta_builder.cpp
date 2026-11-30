#include "diagnostics/logging_control.hpp"

#include "execution/external_eval.hpp"
#include "runtime/knowledge_base.hpp"
#include "rete/compiler/beta_builder.hpp"
#include "rete/compiler/compiled_network.hpp"
#include "rete/nodes.hpp"

#include <algorithm>
#include <regex>
#include <unordered_map>

using namespace rulesforge;

namespace {
struct QueryOutputBinding {
    std::string binding;
    std::string fact_type;
};

bool query_output_pattern_adds_fact(ParsedPattern const& pattern) {
    return pattern.type == PatternType::STANDARD
        || std::holds_alternative<ParsedAccumulate>(pattern.source)
        || std::holds_alternative<ParsedUnnest>(pattern.source);
}

ParsedQuery const* find_query_by_name(std::vector<ParsedQuery> const& queries, std::string const& name) {
    auto it = std::find_if(
        queries.begin(),
        queries.end(),
        [&](ParsedQuery const& query) { return query.name == name; });
    return it == queries.end() ? nullptr : &*it;
}

std::vector<QueryOutputBinding> collect_query_output_bindings(ParsedQuery const& query) {
    std::vector<QueryOutputBinding> outputs;
    for (std::size_t index = static_cast<std::size_t>(query.parameter_count);
         index < query.patterns.size();
         ++index) {
        auto const& pattern = query.patterns[index];
        if (query_output_pattern_adds_fact(pattern) && !pattern.binding.empty()) {
            outputs.push_back(QueryOutputBinding{pattern.binding, pattern.fact_type});
        }
    }
    return outputs;
}

void collect_leaf_constraints(ConstraintNode const* node, std::vector<ParsedConstraint>& out) {
    if (!node) return;
    if (node->type == NodeType::LEAF) {
        ParsedConstraint c = node->constraint;
        // Inline field-binding metadata is for rulesforge/parser symbol resolution; it should not force
        // a token lookup during runtime comparison.
        c.left_binding = std::nullopt;
        out.push_back(std::move(c));
        return;
    }
    for (auto const& child : node->children) {
        collect_leaf_constraints(child.get(), out);
    }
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
                                       bool is_query, int param_count) :
    network_(network), kb_(kb), patterns_(patterns), is_query_build_(is_query), parameter_count_(param_count),
    first_beta_node_in_chain(nullptr), last_node_(nullptr) {}

std::map<std::string, int> const& BetaNetworkBuilder::get_bindings() const { return binding_to_idx_; }

std::shared_ptr<ReteNode> BetaNetworkBuilder::build() {
    logd("BetaNetworkBuilder::build starting. is_query: {}, param_count: {}", is_query_build_, parameter_count_);
    last_node_ = nullptr;
    binding_to_idx_.clear();
    binding_to_fact_type_.clear();
    inline_binding_to_field_.clear();
    first_beta_node_in_chain = nullptr;
    int pattern_depth = 0;

    for (size_t i = 0; i < patterns_.size(); ++i) {
        ParsedPattern& pattern = patterns_[i];

        if (is_query_build_ && i < parameter_count_) {
            logd("  -> Processing query parameter pattern {}/{} at depth {}", i, parameter_count_, pattern_depth);
            if (!pattern.binding.empty()) {
                binding_to_idx_[pattern.binding] = pattern_depth;
                if (!pattern.fact_type.empty()) {
                    binding_to_fact_type_[pattern.binding] = pattern.fact_type;
                }
            }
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
            binding_to_idx_[pattern.binding] = pattern_depth;
        }
        register_pattern_fact_type(pattern);

        if (pattern.constraint_root) {
            collect_inline_bindings(pattern.constraint_root.get(), pattern_depth, pattern.fact_type);
        }

        std::shared_ptr<ReteNode> current_node = create_node_for_pattern(pattern, pattern_depth);

        if (last_node_ == nullptr && current_node) {
            first_beta_node_in_chain = current_node;
            logd("  -> Set first beta node in chain to ID {}", current_node->id);
        }

        if (current_node) { last_node_ = current_node; }

        if (auto* query_call = std::get_if<ParsedQueryCall>(&pattern.source)) {
            auto const* query = find_query_by_name(kb_.get_parser_state().parsed_queries, query_call->query_name);
            if (query != nullptr) {
                auto outputs = collect_query_output_bindings(*query);
                for (auto const& output : outputs) {
                    binding_to_idx_[output.binding] = pattern_depth;
                    if (!output.fact_type.empty()) {
                        binding_to_fact_type_[output.binding] = output.fact_type;
                    }
                    logd("    -> Query call projects binding '{}' at depth {}", output.binding, pattern_depth);
                    ++pattern_depth;
                }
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

void BetaNetworkBuilder::register_pattern_fact_type(ParsedPattern const& pattern) {
    if (!pattern.binding.empty() && !pattern.fact_type.empty()) {
        binding_to_fact_type_[pattern.binding] = pattern.fact_type;
    }
}

void BetaNetworkBuilder::collect_inline_bindings(ConstraintNode const* node, int depth, std::string const& fact_type) {
    if (!node) return;
    if (node->type == NodeType::LEAF && node->constraint.field_binding) {
        binding_to_idx_[*node->constraint.field_binding] = depth;
        inline_binding_to_field_[*node->constraint.field_binding] = node->constraint.left_field;
        if (!fact_type.empty()) {
            binding_to_fact_type_[*node->constraint.field_binding] = fact_type;
        }
    }
    for (auto const& child : node->children) { collect_inline_bindings(child.get(), depth, fact_type); }
}

void BetaNetworkBuilder::normalize_inline_bound_fields(std::vector<ParsedConstraint>& constraints) const {
    auto should_replace_field = [](std::string const& field, std::string const& binding) {
        if (field.empty() || field == "this") {
            return true;
        }
        if (field == binding) {
            return true;
        }
        return !binding.empty() && binding.front() == '$' && field == binding.substr(1);
    };

    for (auto& constraint : constraints) {
        if (constraint.left_binding) {
            auto field_it = inline_binding_to_field_.find(*constraint.left_binding);
            if (field_it != inline_binding_to_field_.end()
                && should_replace_field(constraint.left_field, *constraint.left_binding)) {
                constraint.left_field = field_it->second;
                constraint.cached_left_field_path.clear();
            }
        }
        if (constraint.right_bound_field) {
            auto field_it = inline_binding_to_field_.find(constraint.right_bound_field->first);
            if (field_it != inline_binding_to_field_.end()
                && should_replace_field(
                    constraint.right_bound_field->second,
                    constraint.right_bound_field->first)) {
                constraint.right_bound_field->second = field_it->second;
                constraint.cached_right_field_path.clear();
            }
        }
    }
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_node_for_pattern(ParsedPattern& pattern, int& pattern_depth) {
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
        bool source_or = std::holds_alternative<ParsedAccumulate>(pattern.source) &&
            contains_disjunction(pattern_for_alpha->constraint_root.get());
        if (source_or) {
            // An OR source cannot be split into an AND alpha chain plus joins.
            // Admit the full source tree per (left token, source fact), once.
            collect_leaf_constraints(pattern_for_alpha->constraint_root.get(),join_constraints);
        } else {
            alpha_root = kb_.partition_and_get_alpha_root(*pattern_for_alpha, join_constraints);
        }
        normalize_inline_bound_fields(join_constraints);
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
    if (pattern.type == PatternType::NOT) { return create_negative_node(pattern, join_fact_type, alpha_tails, join_constraints); }
    if (pattern.type == PatternType::EXISTS) { return create_existential_node(pattern, join_fact_type, alpha_tails, join_constraints); }

    return create_standard_node(pattern_depth, join_fact_type, alpha_tails, join_constraints);
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_standard_node(int /*pattern_depth*/,
                                         std::string const& fact_type,
                                         std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                         std::vector<ParsedConstraint> const& join_constraints) {

    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    std::shared_ptr<BaseJoinNode> join_node;
    validate_constraints_compile_time(join_constraints);
    std::vector<std::optional<rulesforge::RuntimePredicateRef>> const runtime_predicates;

    if (!last_node_ && !is_query_build_) {
        // Initial node logic - always CrossProduct
        detail::BetaCacheKey key;
        key.kind = NodeKind::CrossProductJoin;
        key.constraints = join_constraints;
        key.bindings = binding_to_idx_;
        key.eval_scalar_fields = inline_binding_to_field_;

        logd("  -> Creating/Sharing initial CrossProductJoinNode with {} join constraints", join_constraints.size());
        join_node = std::static_pointer_cast<BaseJoinNode>(
            network_.find_or_create_beta_node<CrossProductJoinNode>(parents, std::move(key),
                join_constraints, binding_to_idx_, inline_binding_to_field_, runtime_predicates)
        );
        join_node->set_fact_types(fact_type, binding_to_fact_type_);
        return join_node;
    }

    std::optional<std::pair<std::string, int>> left_hash_info;
    std::optional<std::string> right_hash_field;
    for (auto const& join : join_constraints) {
        if (join.op == CompareOp::EQ && join.right_bound_field) {
            if (auto it_bind = binding_to_idx_.find(join.right_bound_field->first); it_bind != binding_to_idx_.end()) {
                right_hash_field = join.left_field;
                left_hash_info = {{join.right_bound_field->second, it_bind->second}};
                break;
            }
        }
    }

    if (left_hash_info && right_hash_field) {
        logd("  -> Creating/Sharing HashedJoinNode with {} join constraints, left_hash: {}.{}, right_hash: {}",
                  join_constraints.size(), left_hash_info->second, left_hash_info->first, *right_hash_field);

        detail::BetaCacheKey key;
        key.kind = NodeKind::HashedJoin;
        key.constraints = join_constraints;
        key.bindings = binding_to_idx_;
        key.eval_scalar_fields = inline_binding_to_field_;
        key.left_hash_info = *left_hash_info;
        key.right_hash_field = *right_hash_field;

        join_node = std::static_pointer_cast<BaseJoinNode>(
            network_.find_or_create_beta_node<HashedJoinNode>(parents, std::move(key),
                join_constraints, binding_to_idx_, inline_binding_to_field_, runtime_predicates,
                *left_hash_info, *right_hash_field)
        );
    } else {
        logd("  -> Creating/Sharing CrossProductJoinNode with {} join constraints", join_constraints.size());

        detail::BetaCacheKey key;
        key.kind = NodeKind::CrossProductJoin;
        key.constraints = join_constraints;
        key.bindings = binding_to_idx_;
        key.eval_scalar_fields = inline_binding_to_field_;

        join_node = std::static_pointer_cast<BaseJoinNode>(
             network_.find_or_create_beta_node<CrossProductJoinNode>(parents, std::move(key),
                 join_constraints, binding_to_idx_, inline_binding_to_field_, runtime_predicates)
        );
    }

    join_node->set_fact_types(fact_type, binding_to_fact_type_);
    return join_node;
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_negative_node(ParsedPattern& not_pattern,
                                         std::string const& fact_type,
                                         std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                         std::vector<ParsedConstraint> const& join_constraints) {
    logd("  -> Creating/Sharing NotNode with {} join constraints", join_constraints.size());
    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Not;
    key.constraints = join_constraints;
    key.bindings = binding_to_idx_;
    key.eval_scalar_fields = inline_binding_to_field_;

    validate_constraints_compile_time(join_constraints);
    auto node = network_.find_or_create_beta_node<NotNode>(
        parents,
        std::move(key),
        join_constraints,
        binding_to_idx_,
        inline_binding_to_field_,
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    static_cast<BetaConditionNode*>(node.get())->set_fact_types(fact_type, binding_to_fact_type_);
    return node;
}

std::shared_ptr<ReteNode>
BetaNetworkBuilder::create_existential_node(ParsedPattern& /*exists_pattern*/,
                                            std::string const& fact_type,
                                            std::vector<std::shared_ptr<ReteNode>> const& alpha_tails,
                                            std::vector<ParsedConstraint> const& join_constraints) {
    logd("  -> Creating/Sharing ExistsNode with {} join constraints", join_constraints.size());
    std::vector<std::shared_ptr<ReteNode>> parents = alpha_tails;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Exists;
    key.constraints = join_constraints;
    key.bindings = binding_to_idx_;
    key.eval_scalar_fields = inline_binding_to_field_;

    validate_constraints_compile_time(join_constraints);
    auto node = network_.find_or_create_beta_node<ExistsNode>(
        parents,
        std::move(key),
        join_constraints,
        binding_to_idx_,
        inline_binding_to_field_,
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    static_cast<BetaConditionNode*>(node.get())->set_fact_types(fact_type, binding_to_fact_type_);
    return node;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_eval_node(ParsedPattern& p) {
    std::vector<std::shared_ptr<ReteNode>> parents;
    if (last_node_) parents.push_back(last_node_);

    detail::BetaCacheKey key;
    key.kind = NodeKind::Eval;
    key.eval_expr = p.eval_expression.value_or("");
    key.bindings = binding_to_idx_;
    key.eval_scalar_fields = inline_binding_to_field_;

    std::optional<rulesforge::RuntimePredicateRef> eval_runtime_predicate;
    std::vector<std::string> eval_runtime_variables;
    std::vector<EvalNode::EvalRuntimeArgument> runtime_arguments;
    if (p.eval_expression) {
        if (auto external_call = parse_external_eval_call(*p.eval_expression)) {
            bool supported_arguments = true;
            runtime_arguments.clear();
            runtime_arguments.reserve(external_call->arguments.size());
            for (auto const& argument : external_call->arguments) {
                EvalNode::EvalRuntimeArgument runtime_argument;
                runtime_argument.text = argument.text;
                runtime_argument.literal = argument.literal;
                switch (argument.kind) {
                    case ExternalEvalArgumentKind::Variable:
                        runtime_argument.kind = EvalNode::EvalRuntimeArgument::Kind::Variable;
                        break;
                    case ExternalEvalArgumentKind::Literal:
                        runtime_argument.kind = EvalNode::EvalRuntimeArgument::Kind::Literal;
                        break;
                    case ExternalEvalArgumentKind::NumericExpression:
                        runtime_argument.kind = EvalNode::EvalRuntimeArgument::Kind::NumericExpression;
                        break;
                }
                runtime_arguments.push_back(std::move(runtime_argument));
            }
            if (supported_arguments) {
                eval_runtime_predicate = rulesforge::RuntimePredicateRef{
                    rulesforge::RuntimePredicateBackend::Native,
                    rulesforge::RuntimePredicateKind::External,
                    0,
                    CompareOp::None,
                    TemporalOp::None,
                    0,
                    external_call->predicate_name};
            } else {
                runtime_arguments.clear();
            }
        }
    }

    auto node = network_.find_or_create_beta_node<EvalNode>(parents, std::move(key),
        std::move(p.eval_expression.value_or("")),
        binding_to_idx_,
        inline_binding_to_field_,
        eval_runtime_predicate,
        std::move(eval_runtime_variables),
        std::move(runtime_arguments));

    logd("  -> Created/Shared EvalNode (ID: {}), code: '{}'", node->id, p.eval_expression.value_or(""));
    return node;
}

std::shared_ptr<ReteNode> BetaNetworkBuilder::create_query_call_node(ParsedPattern& p, ParsedQueryCall& call) {
    if (!p.binding.empty()) {
        throw std::runtime_error("query call row binding is not supported; use the query result pattern bindings");
    }
    std::vector<std::string> output_bindings;
    if (auto const* query = find_query_by_name(kb_.get_parser_state().parsed_queries, call.query_name)) {
        for (auto const& output : collect_query_output_bindings(*query)) {
            output_bindings.push_back(output.binding);
        }
    }
    auto node = network_.create_node<QueryCallNode>(call, binding_to_idx_, std::move(output_bindings));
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
    normalize_inline_bound_fields(result_constraints);
    validate_constraints_compile_time(result_constraints);
    std::unique_ptr<ConstraintNode> source_root;
    if (acc.source_pattern && contains_disjunction(acc.source_pattern->constraint_root.get())) {
        source_root = std::make_unique<ConstraintNode>(*acc.source_pattern->constraint_root);
        validate_constraints_compile_time(join_constraints);
    }
    std::string const source_fact_type = acc.source_pattern ? acc.source_pattern->fact_type : std::string{};
    auto node =
        network_.create_node<AccumulateNode>(prototype, std::move(acc), p.fact_type, binding_to_idx_,
            join_constraints, inline_binding_to_field_,
            p.constraint_root ? std::make_unique<ConstraintNode>(*p.constraint_root) : nullptr,
            std::move(result_constraints), std::vector<std::optional<rulesforge::RuntimePredicateRef>>{},
            std::move(source_root), std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    node->set_fact_types(source_fact_type, binding_to_fact_type_);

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
        un,
        p.fact_type,
        binding_to_idx_,
        std::move(constraints),
        std::vector<std::optional<rulesforge::RuntimePredicateRef>>{});
    node->set_fact_types(binding_to_fact_type_);

    if (last_node_) {
        logd("    -> Attaching UnnestNode ID {} to previous node ID {}", node->id, last_node_->id);
        last_node_->add_child(node);
    }
    return node;
}
