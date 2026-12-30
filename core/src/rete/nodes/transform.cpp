#include "diagnostics/logging_control.hpp"

#include "runtime/knowledge_base.hpp"
#include "rete/nodes/transform.hpp"
#include "runtime/stateful_session.hpp"
#include "expression_descriptor.hpp"
#include "text/scalar_text.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iosfwd>
#include <limits>

#include <sstream>
#include <span>
#include <stdexcept>
#include <typeinfo>
#include <utility>

using namespace rulesforge;

#include "rete/detail/evaluation.hpp"
#include "diagnostics/rete_counters.hpp"

using namespace rulesforge::rete_detail;

// --- AccumulateNode ---
namespace {
    std::optional<ConstraintValue> get_accumulate_value(
        std::optional<LhsArgumentPlan> const& argument, Fact const& fact, Token const* token) {
        if (!argument) return ConstraintValue{NilValue{}};
        return evaluate_lhs_argument(*argument, &fact, token);
    }

    bool apply_collect_accumulate(NetworkMemory::AccumulateMem::LeftMemoryItem& item,
                                  Fact* fact, bool retract) {
        auto& values = item.contributing_facts_list;
        auto position = std::lower_bound(values.begin(), values.end(), fact->id,
            [](Fact const* value, int64_t id) { return value->id < id; });
        bool const present = position != values.end() && *position == fact;
        if (retract) {
            if (present) values.erase(position);
            return present;
        }
        if (present) return false;
        values.insert(position, fact);
        return true;
    }

}

// --- AccumulateNode ---
AccumulateNode::AccumulateNode(IAccumulator const* prototype, ParsedAccumulate&& accumulate_info,
                               std::string res_fact_type, LhsBindingLayout bindings,
                               std::vector<ParsedConstraint> joins,
                               std::unique_ptr<ConstraintNode> root,
                               std::vector<ParsedConstraint> constraints,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> predicates,
                               std::unique_ptr<ConstraintNode> source,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> source_refs) :
    ReteNode(NodeKind::Accumulate),
    accumulator_prototype(prototype), function_(std::move(accumulate_info.function)), result_fact_type(std::move(res_fact_type)),
    binding_layout_(std::move(bindings)), join_constraints(std::move(joins)),
    result_root(std::move(root)), result_constraints(std::move(constraints)),
    result_predicates(std::move(predicates)), source_root(std::move(source)),
    source_predicates(std::move(source_refs)) {
    group_fields_ = std::move(accumulate_info.group_fields);
    max_groups_ = accumulate_info.max_groups;
    if (max_groups_ && accumulate_info.source_pattern->window_info->type == WindowType::LENGTH)
        group_length_ = accumulate_info.source_pattern->window_info->size;
    if (accumulate_info.argument)
        value_argument_ = lower_lhs_argument(*accumulate_info.argument, binding_layout_);
}

bool AccumulateNode::check_source(StatefulSession& session, Token const& token, Fact const& fact) const {
    g_join_checks.fetch_add(1, std::memory_order_relaxed);
    return execute_rete_predicate(
        source_program_, fact, session.fact_slots_for(&fact), &token, &session.net_mem().fact_slots);
}

void AccumulateNode::left_activate(StatefulSession& session, Token const& token) {
    if (max_groups_) return; // Root groups are created by their first member.
    auto& mem = session.net_mem().accumulate[mem_slot];
    auto const& wme = token.wme;
    if (token.type == PropagationType::RETRACT) {
        auto it = mem.left.find(wme);
        if (it != mem.left.end()) {
            if (auto const* result_wme = std::exchange(it->second.result_wme, nullptr)) {
                Token retract{result_wme, PropagationType::RETRACT};
                for (auto* child : children_raw) child->left_activate(session, retract);
            }
            if (!it->second.temporary_result) session.retract_fact(it->second.result_fact);
            mem.left.erase(it);
        }
        return;
    }
    if (mem.left.count(wme)) return;
    NetworkMemory::AccumulateMem::LeftMemoryItem new_item;
    new_item.wme = wme;
    new_item.temporary_result = session.query_scratch_ != nullptr;
    new_item.accumulator = accumulator_prototype->clone();
    bool is_collect_accumulate = function_ == "collect";
    for (auto const& [fact_id, fact_ptr] : mem.right) {
        if (check_source(session, token, *fact_ptr)) {
            if (is_collect_accumulate) {
                apply_collect_accumulate(new_item, fact_ptr, false);
            } else {
                if (auto value_opt = get_accumulate_value(value_argument_, *fact_ptr, &token)) {
                    new_item.accumulator->accumulate(*value_opt);
                }
            }
        }
    }
    mem.left[wme] = std::move(new_item);
    update_and_propagate_result(session, mem.left[wme]);
}

void AccumulateNode::grouped_activate(StatefulSession& session, Fact* fact, PropagationType operation) {
    if (!session.is_event_time_mode() || operation == PropagationType::MODIFY)
        throw std::invalid_argument("group_by requires immutable continuous events");
    Token root{session.get_dummy_wme(), PropagationType::ASSERT};
    if (!check_source(session, root, *fact)) return;
    std::vector<std::string> keys;
    keys.reserve(group_fields_.size());
    for (auto const& name : group_fields_) {
        auto field = fact->get_field(name);
        if (!field || !std::holds_alternative<std::string>(*field))
            throw std::invalid_argument("Missing String group_by field: " + name);
        keys.push_back(std::move(std::get<std::string>(*field)));
    }
    auto& groups = session.net_mem().accumulate[mem_slot].groups;
    auto group = groups.find(keys);
    if (operation == PropagationType::RETRACT) {
        if (group == groups.end()) return;
        auto& [item, members] = group->second;
        auto const member = std::find_if(members.begin(), members.end(),
            [fact](auto const& entry) { return entry.first == fact->id; });
        if (member == members.end()) return; // Already outside this tuple's length window.
        item.accumulator->reverse(member->second);
        members.erase(member);
        if (members.empty()) {
            if (item.result_wme) {
                Token retract{item.result_wme, PropagationType::RETRACT};
                for (auto* child : children_raw) child->left_activate(session, retract);
            }
            if (item.result_fact) session.retract_fact(item.result_fact);
            groups.erase(group);
            return;
        }
    } else {
        auto value = get_accumulate_value(value_argument_, *fact, &root);
        if (!value) return;
        if (group == groups.end()) {
            if (groups.size() >= max_groups_) throw std::length_error("group_by live group limit exceeded");
            group = groups.try_emplace(std::move(keys)).first;
            group->second.item.wme = root.wme;
            group->second.item.accumulator = accumulator_prototype->clone();
        }
        auto& [item, members] = group->second;
        if (group_length_ && members.size() == static_cast<std::size_t>(group_length_)) {
            item.accumulator->reverse(members.front().second);
            members.pop_front();
        }
        members.emplace_back(fact->id, std::move(*value));
        item.accumulator->accumulate(members.back().second);
    }
    update_and_propagate_result(session, group->second.item, &group->first);
}

void AccumulateNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (max_groups_) return grouped_activate(session, fact, p_type);
    auto& mem = session.net_mem().accumulate[mem_slot];

    // Skip our own result facts to prevent self-referential infinite loop
    for (auto const& [wme_ptr, item] : mem.left) {
        if (item.result_fact == fact) {
            return;
        }
    }
    bool is_collect_accumulate = function_ == "collect";

    // MODIFY requires full rebuild — the old field values are unknown
    if (p_type == PropagationType::MODIFY) {
        mem.right[fact->id] = fact;
        for (auto& [wme_ptr, item] : mem.left) {
            Token current_token{item.wme, PropagationType::ASSERT};
            item.accumulator->clear();
            item.contributing_facts_list.clear();
            for (auto const& [fact_id, f_ptr] : mem.right) {
                if (check_source(session, current_token, *f_ptr)) {
                    if (is_collect_accumulate) {
                        apply_collect_accumulate(item, f_ptr, false);
                    } else {
                        if (auto value_opt = get_accumulate_value(value_argument_, *f_ptr, &current_token)) {
                            item.accumulator->accumulate(*value_opt);
                        }
                    }
                }
            }
            update_and_propagate_result(session, item);
        }
        return;
    }

    // ASSERT: incremental add
    if (p_type == PropagationType::ASSERT) {
        mem.right[fact->id] = fact;
        for (auto& [wme_ptr, item] : mem.left) {
            Token token{item.wme, PropagationType::ASSERT};
            if (check_source(session, token, *fact)) {
                if (is_collect_accumulate) {
                    if (apply_collect_accumulate(item, fact, false)) {
                        update_and_propagate_result(session, item);
                    }
                } else {
                    if (auto value_opt = get_accumulate_value(value_argument_, *fact, &token)) {
                        item.accumulator->accumulate(*value_opt);
                        update_and_propagate_result(session, item);
                    }
                }
            }
        }
        return;
    }

    // RETRACT: incremental remove
    if (mem.right.count(fact->id) == 0) return;
    for (auto& [wme_ptr, item] : mem.left) {
        Token token{item.wme, PropagationType::ASSERT};
        if (check_source(session, token, *fact)) {
            if (is_collect_accumulate) {
                if (apply_collect_accumulate(item, fact, true)) {
                    update_and_propagate_result(session, item);
                }
            } else {
                if (auto value_opt = get_accumulate_value(value_argument_, *fact, &token)) {
                    item.accumulator->reverse(*value_opt);
                    update_and_propagate_result(session, item);
                }
            }
        }
    }
    mem.right.erase(fact->id);
}

void AccumulateNode::right_activate_batch(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    if (max_groups_) {
        for (auto* fact : facts) grouped_activate(session, fact, p_type);
        return;
    }
    if (p_type != PropagationType::ASSERT) {
        for (Fact* fact : facts) right_activate(session, fact, p_type);
        return;
    }
    auto& mem = session.net_mem().accumulate[mem_slot];
    bool is_collect_accumulate = function_ == "collect";

    // Store all facts into right memory first
    for (auto& fact : facts) {
        mem.right[fact->id] = fact;
    }

    // Single pass over left memory, accumulate all new facts per token
    for (auto& [wme_ptr, item] : mem.left) {
        Token token{item.wme, PropagationType::ASSERT};
        bool changed = false;
        for (auto& fact : facts) {
            if (check_source(session, token, *fact)) {
                if (is_collect_accumulate) {
                    if (apply_collect_accumulate(item, fact, false)) {
                        changed = true;
                    }
                } else {
                    if (auto value_opt = get_accumulate_value(value_argument_, *fact, &token)) {
                        item.accumulator->accumulate(*value_opt);
                        changed = true;
                    }
                }
            }
        }
        if (changed) {
            update_and_propagate_result(session, item);
        }
    }
}

void AccumulateNode::update_and_propagate_result(StatefulSession& session,
        NetworkMemory::AccumulateMem::LeftMemoryItem& item, std::vector<std::string> const* keys) {
    bool const collect = function_ == "collect";
    ConstraintValue result = collect
        ? ConstraintValue{FactList{item.contributing_facts_list}}
        : item.accumulator->get_result();
    bool const absent = std::holds_alternative<NilValue>(result) &&
        (function_ == "avg" || function_ == "min" || function_ == "max");

    if (auto const* result_wme = std::exchange(item.result_wme, nullptr)) {
        Token retract_token{result_wme, PropagationType::RETRACT};
        for (auto* child : children_raw) child->left_activate(session, retract_token);
    }
    if (absent) {
        if (!item.temporary_result) session.retract_fact(item.result_fact);
        item.result_fact = nullptr;
        return;
    }

    auto modifier = [&](Fact& fact) {
        fact.fields["result"] = result;
        if (keys) {
            for (std::size_t i = 0; i < keys->size(); ++i)
                fact.fields[group_fields_[i]] = (*keys)[i];
        }
        if (collect) return;

        double real = 0.0;
        ConstraintValue integral = NilValue{};
        if (auto const* integer = std::get_if<int64_t>(&result)) {
            integral = *integer;
            real = static_cast<double>(*integer);
        } else if (auto const* number = std::get_if<double>(&result)) {
            real = *number;
            constexpr double lower = static_cast<double>(std::numeric_limits<int64_t>::min());
            constexpr double upper = -lower;
            if (real >= lower && real < upper) integral = static_cast<int64_t>(real);
        }
        fact.fields["intValue"] = integral;
        fact.fields["longValue"] = integral;
        fact.fields["doubleValue"] = real;
        fact.fields["floatValue"] = real;
        fact.fields["value"] = result;
        if (!item.temporary_result && session.schema_validator_) {
            session.schema_validator_->prepare_rhs_insert(fact);
        }
    };

    if (item.temporary_result) {
        if (!item.result_fact) item.result_fact = session.make_query_fact(result_fact_type);
        modifier(*item.result_fact);
        session.sync_temporary_slots(*item.result_fact);
    } else if (!item.result_fact) {
        item.result_fact = session.create_fact(result_fact_type);
        modifier(*item.result_fact);
        bool const builtin_aggregate_carrier =
            (collect && result_fact_type == "List") ||
            (!collect && result_fact_type == "Number" &&
             !session.has_type_declaration(result_fact_type));
        if (builtin_aggregate_carrier) {
            // Built-in aggregate carrier (List / Number) typed at compile time.
            item.result_fact->type = result_fact_type;
            session.add_fact_impl(item.result_fact, StatefulSession::FactOrigin::Aggregate);
        } else {
            session.add_rhs_fact(item.result_fact);
        }
    } else {
        session.update_fact(item.result_fact, modifier);
    }
    auto result_wme = session.get_or_create_wme(item.wme, item.result_fact);
    Token assert_token{result_wme, PropagationType::ASSERT};
    if (execute_rete_predicate(
            result_program_, *item.result_fact, session.fact_slots_for(item.result_fact),
            &assert_token, &session.net_mem().fact_slots)) {
        item.result_wme = result_wme;
        for (auto* child : children_raw) child->left_activate(session, assert_token);
    }
}

void AccumulateNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"AccumulateNode (" << id << ")\\nFunction: " << function_;
    if (value_argument_) {
        if (auto const* reference = std::get_if<LhsFieldAccess>(&*value_argument_))
            os << "\\nField: " << reference->field;
        else if (auto const* program = std::get_if<LhsExpressionPlan>(&*value_argument_))
            os << "\\nExpression: " << program->program->expression_string();
        else os << "\\nLiteral: " << to_string(std::get<ConstraintValue>(*value_argument_));
    }
    os << "\\nResult Type: " << result_fact_type;
    if (!join_constraints.empty()) {
        os << "\\nJoins:";
        for (auto const& join : join_constraints) { os << "\\n" << constraint_to_string(join); }
    }
    os << "\", shape=cylinder, style=filled, fillcolor=plum];";
}

// =========================================================================
// === WINDOW NODE =========================================================
// =========================================================================

namespace {
std::optional<int64_t> window_start(int64_t watermark, int64_t duration) {
    if (watermark < std::numeric_limits<int64_t>::min() + duration) {
        return std::nullopt;
    }
    return watermark - duration;
}

int64_t window_timestamp(StatefulSession const& session, Fact const& fact) {
    if (auto timestamp = session.fact_event_time(&fact)) return *timestamp;
    auto timestamp = fact.get_field("timestamp");
    if (timestamp && std::holds_alternative<int64_t>(*timestamp)) {
        return std::get<int64_t>(*timestamp);
    }
    throw std::invalid_argument("Time-window fact requires an event timestamp in milliseconds");
}
} // namespace

WindowNode::WindowNode(ParsedWindow const& window_info)
    : ReteNode(NodeKind::Window), info(window_info) {
    if (info.size <= 0) throw std::invalid_argument("Window size must be positive");
}

void WindowNode::right_activate(StatefulSession& session, Fact* fact, PropagationType operation) {
    auto& entries = session.net_mem().window.at(mem_slot).entries;
    auto propagate = [&](PropagationType type) {
        for (auto* child : children_raw) child->right_activate(session, fact, type);
    };

    if (operation != PropagationType::ASSERT) {
        auto found = std::find_if(entries.begin(), entries.end(),
                                  [fact](auto const& item) { return item.fact == fact; });
        if (found == entries.end()) return;
        bool const visible = found->visible;
        if (operation == PropagationType::RETRACT) entries.erase(found);
        if (visible) propagate(operation);
        return;
    }

    if (info.type == WindowType::LENGTH) {
        entries.push_back({fact, 0, true});
        evaluate_expiration(session);
        propagate(PropagationType::ASSERT);
        return;
    }

    auto const watermark = session.event_time_watermark();
    if (!watermark && !session.is_event_time_mode()) {
        throw std::invalid_argument("Time windows require an explicit event-time watermark");
    }
    auto const timestamp = window_timestamp(session, *fact);
    auto const start = watermark ? window_start(*watermark, info.size) : std::nullopt;
    if (start && timestamp <= *start) return;

    // Time membership follows the timestamp captured on admission. The
    // session retains the fact through pending, visible, and retract states.
    bool const visible = watermark && timestamp <= *watermark;
    auto position = std::upper_bound(entries.begin(), entries.end(), timestamp,
        [](int64_t time, auto const& item) { return time < item.timestamp; });
    entries.insert(position, {fact, timestamp, visible});
    if (visible) propagate(PropagationType::ASSERT);
}

std::size_t WindowNode::evaluate_expiration(StatefulSession& session) {
    auto& entries = session.net_mem().window.at(mem_slot).entries;
    auto first_retained = entries.begin();
    auto const watermark = session.event_time_watermark();
    if (info.type == WindowType::LENGTH) {
        auto const limit = static_cast<std::uint64_t>(info.size);
        if (entries.size() > limit) first_retained += entries.size() - limit;
    } else {
        if (!watermark) return 0;
        if (auto const start = window_start(*watermark, info.size)) {
            first_retained = std::upper_bound(entries.begin(), entries.end(), *start,
                [](int64_t time, auto const& item) { return time < item.timestamp; });
        }
    }

    auto const expired = static_cast<std::size_t>(first_retained - entries.begin());
    for (auto it = entries.begin(); it != first_retained; ++it) {
        if (it->visible) {
            for (auto* child : children_raw) {
                child->right_activate(session, it->fact, PropagationType::RETRACT);
            }
        }
    }
    entries.erase(entries.begin(), first_retained);

    if (info.type == WindowType::TIME) {
        for (auto& entry : entries) {
            if (entry.timestamp > *watermark) break;
            if (entry.visible) continue;
            entry.visible = true;
            for (auto* child : children_raw) {
                child->right_activate(session, entry.fact, PropagationType::ASSERT);
            }
        }
    }
    return expired;
}

void WindowNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"WindowNode (" << id << ")\\n"
       << (info.type == WindowType::TIME ? "TIME " : "LENGTH ") << info.size
       << "\", shape=box3d, style=filled, fillcolor=lightblue];";
}
// --- UnnestNode ---
UnnestNode::UnnestNode(
    LhsFieldAccess source_access,
    std::string target_fact_type,
    LhsBindingLayout bindings,
    std::vector<ParsedConstraint> constraints,
    std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates) :
    ReteNode(NodeKind::Unnest),
    source_access_(std::move(source_access)),
    target_fact_type_(std::move(target_fact_type)),
    binding_layout_(std::move(bindings)),
    constraints_(std::move(constraints)),
    runtime_predicates_(std::move(runtime_predicates)) {
    for (auto& constraint : constraints_) {
        if (constraint.left_field.find('.') != std::string::npos
            || constraint.left_field.find('[') != std::string::npos) {
            constraint.cached_left_field_path = parse_field_path(constraint.left_field);
        }
    }
}

void UnnestNode::left_activate(StatefulSession& session, Token const& token) {
    if (session.maybe_stage_left_for_segment(*this, token)) return;
    auto& mem = session.net_mem().unnest[mem_slot];

    if (token.type == PropagationType::RETRACT) {
        auto it = mem.parent_to_children.find(token.wme);
        if (it != mem.parent_to_children.end()) {
            for (auto const& child_wme : it->second.second) {
                Token child_token{child_wme, PropagationType::RETRACT};
                for (auto* child : children_raw) { child->left_activate(session, child_token); }
            }
            mem.parent_to_children.erase(it);
        }
        return;
    }

    auto value = read_lhs_field(source_access_, nullptr, &token);
    if (!value) return;

    std::vector<TokenWME const*> child_wmes;
    if (auto const* collection = std::get_if<FactList>(&*value)) {
        auto const& list = collection->facts;
        if (list.empty()) return;
        child_wmes.reserve(list.size());
        for (auto const& item_fact : list) {
            if (item_fact == nullptr) {
                continue;
            }
            if (!target_fact_type_.empty() && item_fact->type != target_fact_type_) {
                continue;
            }
            auto const* item_slots = session.sync_fact_slots(*item_fact);
            auto new_wme = session.get_or_create_wme(token.wme, item_fact);
            Token new_token{new_wme, PropagationType::ASSERT};
            if (!execute_rete_predicate(
                    unnest_program_, *item_fact, item_slots, &new_token, &session.net_mem().fact_slots)) {
                continue;
            }
            child_wmes.push_back(new_wme);
            for (auto* c : children_raw) { c->left_activate(session, new_token); }
        }
    }

    mem.parent_to_children[token.wme] = {token.wme, std::move(child_wmes)};
}

void UnnestNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"UnnestNode (" << id << ")\\nFrom slot: "
       << source_access_.token_depth.value() << "." << source_access_.field
       << "\", shape=trapezium, style=filled, fillcolor=darksalmon];";
}

// --- EvalNode ---
EvalNode::EvalNode(rulesforge::ParsedEval eval, LhsBindingLayout const& bindings) :
    ReteNode(NodeKind::Eval), source_(std::move(eval.source)) {
    if (auto const* call = std::get_if<rulesforge::NativeEvalCall>(&eval.body)) {
        eval_runtime_predicate_ = rulesforge::RuntimePredicateRef{
            rulesforge::RuntimePredicateBackend::Native,
            rulesforge::RuntimePredicateKind::External,
            0, CompareOp::None, TemporalOp::None, 0, call->predicate_name};
        arguments_.reserve(call->arguments.size());
        for (auto const& argument : call->arguments)
            arguments_.push_back(lower_lhs_argument(argument, bindings));
    } else {
        expression_ = lower_lhs_expression(
            std::get<std::shared_ptr<ExpressionDescriptor>>(std::move(eval.body)),
            bindings);
    }
}

void EvalNode::left_activate(StatefulSession& session, Token const& token) {
    if (session.maybe_stage_left_for_segment(*this, token)) return;
    auto const* wme = token.wme;
    auto& mem = session.net_mem().eval[mem_slot];
    if (token.type == PropagationType::RETRACT) {
        if (mem.memory.erase(wme) > 0) {
            for (auto* c : children_raw) { c->left_activate(session, token); }
        }
        return;
    }
    bool result = false;
    if (eval_runtime_predicate_) {
        auto kb = session.get_knowledge_base();
        if (!kb) throw std::runtime_error("KnowledgeBase is required for eval(...) predicate");
        std::vector<ConstraintValue> args;
        args.reserve(arguments_.size());
        for (auto const& argument : arguments_) {
            auto value = evaluate_lhs_argument(argument, nullptr, &token);
            if (!value) return;
            if (std::holds_alternative<LhsExpressionPlan>(argument)) {
                auto numeric = numeric_value(*value);
                if (!numeric) return;
                args.push_back(*numeric);
            } else {
                args.push_back(std::move(*value));
            }
        }
        auto runtime_result = kb->runtime_predicate(*eval_runtime_predicate_, args);
        if (!runtime_result)
            throw_lhs_runtime_predicate_failed(*eval_runtime_predicate_, "eval(...) predicate");
        result = *runtime_result;
    } else {
        auto evaluated = evaluate_lhs_expression(*expression_, nullptr, &token);
        if (!evaluated) return;
        result = rulesforge::ExpressionDescriptor::truthy(*evaluated);
    }
    if (result) {
        mem.memory[wme] = wme;
        for (auto* c : children_raw) { c->left_activate(session, token); }
    }
}

void EvalNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"EvalNode (" << id << ")\\n" << source_;
    if (eval_runtime_predicate_) {
        os << "\\nNative eval predicate: " << eval_runtime_predicate_->external_name;
    }
    os << "\", shape=underline, style=filled, fillcolor=orchid];";
}
