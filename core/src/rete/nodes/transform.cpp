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
#include <chrono>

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
        if (!argument) return std::nullopt;
        return evaluate_lhs_argument(*argument, &fact, token);
    }

    bool uses_numeric_accumulate(std::string const& function, std::optional<LhsArgumentPlan> const& argument) {
        if (function == "count") {
            return !argument ||
                !std::holds_alternative<LhsExpressionPlan>(*argument);
        }
        if (function != "sum" && function != "average"
            && function != "min" && function != "max") {
            return false;
        }
        return argument.has_value();
    }

    bool uses_collect_accumulate(std::string const& function, std::optional<LhsArgumentPlan> const& argument) {
        return (!argument ||
            !std::holds_alternative<LhsExpressionPlan>(*argument))
            && (function == "collect" || function == "collectList" || function == "collectSet");
    }

    void reset_collect_accumulate(NetworkMemory::AccumulateMem::LeftMemoryItem& item) {
        item.contributing_facts_list.clear();
        item.contributing_facts_set.clear();
    }

    bool apply_collect_accumulate(
        StatefulSession& session,
        std::string const& function,
        NetworkMemory::AccumulateMem::LeftMemoryItem& item,
        Fact* fact,
        std::int64_t direction) {
        (void)session;
        if (function == "collectSet") {
            if (direction >= 0) {
                return item.contributing_facts_set.insert(fact).second;
            }
            return item.contributing_facts_set.erase(fact) > 0;
        } else if (function == "collect" || function == "collectList") {
            if (direction >= 0) {
                item.contributing_facts_list.push_back(fact);
                return true;
            }
            auto it = std::find(item.contributing_facts_list.begin(), item.contributing_facts_list.end(), fact);
            if (it == item.contributing_facts_list.end()) {
                return false;
            }
            item.contributing_facts_list.erase(it);
            return true;
        } else {
            throw_lhs_runtime_not_lowered("collect accumulate kernel");
        }
    }

    FactList collect_accumulate_result(
        StatefulSession& session,
        std::string const& function,
        NetworkMemory::AccumulateMem::LeftMemoryItem const& item) {
        (void)session;
        FactList result;
        if (function == "collectSet") {
            result.facts.assign(item.contributing_facts_set.begin(), item.contributing_facts_set.end());
        } else if (function == "collect" || function == "collectList") {
            result.facts = item.contributing_facts_list;
        } else {
            throw_lhs_runtime_not_lowered("collect accumulate result");
        }
        return result;
    }

    void reset_numeric_accumulate(NetworkMemory::AccumulateMem::LeftMemoryItem& item) {
        item.numeric_sum = 0.0;
        item.numeric_extreme = 0.0;
        item.aggregate_count = 0;
        item.sum_is_double = false;
        item.numeric_values.clear();
    }

    bool apply_numeric_accumulate(
        std::string const& function,
        std::optional<LhsArgumentPlan> const& argument,
        NetworkMemory::AccumulateMem::LeftMemoryItem& item,
        Fact const& fact,
        Token const* token,
        std::int64_t direction) {
        if (function == "count") {
            item.aggregate_count += direction;
            return true;
        }

        if (function == "sum" || function == "average") {
            auto value_opt = get_accumulate_value(argument, fact, token);
            if (!value_opt) {
                return false;
            }
            if (!std::holds_alternative<int64_t>(*value_opt) && !std::holds_alternative<double>(*value_opt)) {
                return false;
            }
            double numeric_value = std::holds_alternative<int64_t>(*value_opt)
                ? static_cast<double>(std::get<int64_t>(*value_opt))
                : std::get<double>(*value_opt);
            item.numeric_sum += numeric_value * static_cast<double>(direction);
            if (function == "average") {
                item.aggregate_count += direction;
            }
            if (std::holds_alternative<double>(*value_opt)) {
                item.sum_is_double = true;
            }
            return true;
        }

        if (function == "min" || function == "max") {
            auto value_opt = get_accumulate_value(argument, fact, token);
            if (!value_opt) {
                return false;
            }
            double numeric_value = 0.0;
            if (std::holds_alternative<int64_t>(*value_opt)) {
                numeric_value = static_cast<double>(std::get<int64_t>(*value_opt));
            } else if (std::holds_alternative<double>(*value_opt)) {
                numeric_value = std::get<double>(*value_opt);
                item.sum_is_double = true;
            } else {
                return false;
            }

            if (direction >= 0) {
                item.numeric_values.insert(numeric_value);
            } else {
                auto it = item.numeric_values.find(numeric_value);
                if (it != item.numeric_values.end()) {
                    item.numeric_values.erase(it);
                }
            }

            if (item.numeric_values.empty()) {
                item.numeric_extreme = 0.0;
                return true;
            }

            double result = *item.numeric_values.begin();
            for (auto it = std::next(item.numeric_values.begin());
                 it != item.numeric_values.end();
                 ++it) {
                result = (function == "min") ? std::min(result, *it) : std::max(result, *it);
            }
            item.numeric_extreme = result;
            return true;
        }

        throw_lhs_runtime_not_lowered("accumulate kernel");
    }

    ConstraintValue numeric_accumulate_result(
        std::string const& function,
        NetworkMemory::AccumulateMem::LeftMemoryItem const& item) {
        if (function == "count") {
            return item.aggregate_count;
        }
        if (function == "average") {
            if (item.aggregate_count == 0) {
                return 0.0;
            }
            return item.numeric_sum / static_cast<double>(item.aggregate_count);
        }
        if (function == "min" || function == "max") {
            if (item.sum_is_double) {
                return item.numeric_extreme;
            }
            return static_cast<int64_t>(item.numeric_extreme);
        }
        if (item.sum_is_double) {
            return item.numeric_sum;
        }
        return static_cast<int64_t>(item.numeric_sum);
    }
}

// --- AccumulateNode ---
AccumulateNode::AccumulateNode(IAccumulator const* prototype, ParsedAccumulate&& accumulate_info,
                               std::string res_fact_type,std::map<std::string, int> bindings,
                               std::vector<ParsedConstraint> joins,
                               std::map<std::string, std::string> scalar_fields,
                               std::unique_ptr<ConstraintNode> root,
                               std::vector<ParsedConstraint> constraints,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> predicates,
                               std::unique_ptr<ConstraintNode> source,
                               std::vector<std::optional<rulesforge::RuntimePredicateRef>> source_refs) :
    ReteNode(NodeKind::Accumulate),
    accumulator_prototype(prototype), function_(std::move(accumulate_info.function)), result_fact_type(std::move(res_fact_type)),
    binding_to_token_idx(std::move(bindings)), join_constraints(std::move(joins)),
    scalar_binding_fields(std::move(scalar_fields)),
    result_root(std::move(root)), result_constraints(std::move(constraints)),
    result_predicates(std::move(predicates)), source_root(std::move(source)),
    source_predicates(std::move(source_refs)) {
    if (accumulate_info.argument) {
        // Direct references were normalized by semantic analysis; computed
        // arguments retain their own source-local and enclosing alias names.
        bool const computed = std::holds_alternative<std::shared_ptr<ExpressionDescriptor>>(
            *accumulate_info.argument);
        value_argument_ = lower_lhs_argument(*accumulate_info.argument, &binding_to_token_idx,
            computed ? &accumulate_info.inline_binding_to_field : nullptr,
            computed ? &accumulate_info.source_bindings : nullptr, false);
    }
}

bool AccumulateNode::check_source(StatefulSession& session, Token const& token, Fact const& fact) const {
    g_join_checks.fetch_add(1, std::memory_order_relaxed);
    return execute_rete_predicate(
        source_program_, fact, session.fact_slots_for(&fact), &token, &session.net_mem().fact_slots);
}

void AccumulateNode::left_activate(StatefulSession& session, Token const& token) {
    auto& mem = session.net_mem().accumulate[mem_slot];
    auto const& wme = token.wme;
    if (token.type == PropagationType::RETRACT) {
        auto it = mem.left.find(wme);
        if (it != mem.left.end()) {
            if (it->second.result_propagated) {
                it->second.result_propagated = false;
                auto result_wme = session.get_or_create_wme(it->second.wme, it->second.result_fact);
                Token retract{result_wme, PropagationType::RETRACT};
                for (auto* child : children_raw) child->left_activate(session, retract);
            }
            session.retract_fact(it->second.result_fact);
            mem.left.erase(it);
        }
        return;
    }
    if (mem.left.count(wme)) return;
    NetworkMemory::AccumulateMem::LeftMemoryItem new_item;
    new_item.wme = wme;
    new_item.accumulator = accumulator_prototype->clone();
    new_item.result_fact = session.create_fact(result_fact_type);
    bool is_numeric_accumulate = uses_numeric_accumulate(function_, value_argument_);
    bool is_collect_accumulate = uses_collect_accumulate(function_, value_argument_);
    for (auto const& [fact_id, fact_ptr] : mem.right) {
        if (check_source(session, token, *fact_ptr)) {
            if (is_numeric_accumulate) {
                apply_numeric_accumulate(function_, value_argument_, new_item, *fact_ptr, &token, 1);
            } else if (is_collect_accumulate) {
                apply_collect_accumulate(session, function_, new_item, fact_ptr, 1);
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

void AccumulateNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().accumulate[mem_slot];

    // Skip our own result facts to prevent self-referential infinite loop
    for (auto const& [wme_ptr, item] : mem.left) {
        if (item.result_fact == fact) {
            return;
        }
    }

    bool is_numeric_accumulate = uses_numeric_accumulate(function_, value_argument_);
    bool is_collect_accumulate = uses_collect_accumulate(function_, value_argument_);

    // MODIFY requires full rebuild — the old field values are unknown
    if (p_type == PropagationType::MODIFY) {
        mem.right[fact->id] = fact;
        for (auto& [wme_ptr, item] : mem.left) {
            Token current_token{item.wme, PropagationType::ASSERT};
            item.accumulator->clear();
            reset_numeric_accumulate(item);
            reset_collect_accumulate(item);
            for (auto const& [fact_id, f_ptr] : mem.right) {
                if (check_source(session, current_token, *f_ptr)) {
                    if (is_numeric_accumulate) {
                        apply_numeric_accumulate(function_, value_argument_, item, *f_ptr, &current_token, 1);
                    } else if (is_collect_accumulate) {
                        apply_collect_accumulate(session, function_, item, f_ptr, 1);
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
                if (is_numeric_accumulate) {
                    if (apply_numeric_accumulate(function_, value_argument_, item, *fact, &token, 1)) {
                        update_and_propagate_result(session, item);
                    }
                } else if (is_collect_accumulate) {
                    if (apply_collect_accumulate(session, function_, item, fact, 1)) {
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
            if (is_numeric_accumulate) {
                if (apply_numeric_accumulate(function_, value_argument_, item, *fact, &token, -1)) {
                    update_and_propagate_result(session, item);
                }
            } else if (is_collect_accumulate) {
                if (apply_collect_accumulate(session, function_, item, fact, -1)) {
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
    auto& mem = session.net_mem().accumulate[mem_slot];
    bool is_numeric_accumulate = uses_numeric_accumulate(function_, value_argument_);
    bool is_collect_accumulate = uses_collect_accumulate(function_, value_argument_);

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
                if (is_numeric_accumulate) {
                    if (apply_numeric_accumulate(function_, value_argument_, item, *fact, &token, 1)) {
                        changed = true;
                    }
                } else if (is_collect_accumulate) {
                    if (apply_collect_accumulate(session, function_, item, fact, 1)) {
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

void AccumulateNode::right_activate_deferred(StatefulSession& session, Fact* fact, PropagationType p_type) {
    auto& mem = session.net_mem().accumulate[mem_slot];
    mem.pending_facts.push_back(fact);
    mem.dirty = true;
    session.mark_pending_deferred();
}

void AccumulateNode::right_activate_batch_deferred(StatefulSession& session, std::vector<Fact*>& facts, PropagationType p_type) {
    auto& mem = session.net_mem().accumulate[mem_slot];
    mem.pending_facts.insert(mem.pending_facts.end(), facts.begin(), facts.end());
    mem.dirty = true;
    session.mark_pending_deferred();
}

bool AccumulateNode::flush_pending(StatefulSession& session) {
    auto& mem = session.net_mem().accumulate[mem_slot];
    if (!mem.dirty) return false;
    mem.dirty = false;
    auto pending = std::move(mem.pending_facts);
    mem.pending_facts.clear();
    right_activate_batch(session, pending, PropagationType::ASSERT);
    return true;
}

void AccumulateNode::update_and_propagate_result(StatefulSession& session, NetworkMemory::AccumulateMem::LeftMemoryItem& item) {
    bool is_new_fact = (item.result_fact->id == 0);
    auto modifier = [&](Fact& f) {
        if (uses_collect_accumulate(function_, value_argument_)) {
            f.fields["result"] = collect_accumulate_result(session, function_, item);
        } else if (uses_numeric_accumulate(function_, value_argument_)) {
            ConstraintValue result_val = numeric_accumulate_result(function_, item);
            f.fields["result"] = result_val;

            double numeric_result = 0.0;
            if (std::holds_alternative<int64_t>(result_val)) {
                numeric_result = static_cast<double>(std::get<int64_t>(result_val));
            } else if (std::holds_alternative<double>(result_val)) {
                numeric_result = std::get<double>(result_val);
            }
            f.fields["intValue"] = static_cast<int64_t>(numeric_result);
            f.fields["longValue"] = static_cast<int64_t>(numeric_result);
            f.fields["doubleValue"] = numeric_result;
            f.fields["floatValue"] = numeric_result;
            f.fields["value"] = numeric_result;
        } else {
            ConstraintValue result_val = item.accumulator->get_result();
            f.fields["result"] = result_val;

            // For Number type, provide Java-like accessor methods (intValue, doubleValue, etc.)
            // This fulfills the contract promised by the Number type schema
            double numeric_result = 0.0;
            if (std::holds_alternative<int64_t>(result_val)) {
                numeric_result = static_cast<double>(std::get<int64_t>(result_val));
            } else if (std::holds_alternative<double>(result_val)) {
                numeric_result = std::get<double>(result_val);
            }
            f.fields["intValue"] = static_cast<int64_t>(numeric_result);
            f.fields["longValue"] = static_cast<int64_t>(numeric_result);
            f.fields["doubleValue"] = numeric_result;
            f.fields["floatValue"] = numeric_result;
            f.fields["value"] = numeric_result;
        }
    };
    if (is_new_fact) {
        modifier(*item.result_fact);
        session.add_fact(item.result_fact);
    } else {
        if (item.result_propagated) {
            item.result_propagated = false;
            auto result_wme = session.get_or_create_wme(item.wme, item.result_fact);
            Token retract_token{result_wme, PropagationType::RETRACT};
            for (auto* c : children_raw) { c->left_activate(session, retract_token); }
        }
        session.update_fact(item.result_fact, modifier);
    }
    auto result_wme = session.get_or_create_wme(item.wme, item.result_fact);
    Token assert_token{result_wme, PropagationType::ASSERT};
    if (execute_rete_predicate(
            result_program_, *item.result_fact, session.fact_slots_for(item.result_fact),
            &assert_token, &session.net_mem().fact_slots)) {
        item.result_propagated = true;
        for (auto* c : children_raw) { c->left_activate(session, assert_token); }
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

WindowNode::WindowNode(ParsedWindow const& window_info)
    : ReteNode(NodeKind::Window), info(window_info) {}

void WindowNode::right_activate(StatefulSession& session, Fact* fact, PropagationType p_type) {
    if (mem_slot < 0 || static_cast<size_t>(mem_slot) >= session.net_mem().window.size()) {
        throw std::runtime_error("WindowNode memory slot is not initialized");
    }
    auto& mem = session.net_mem().window[mem_slot];

    if (p_type == PropagationType::RETRACT) {
        auto position = std::find(mem.facts.begin(), mem.facts.end(), fact);
        if (position != mem.facts.end()) {
            mem.facts.erase(position);
            for (auto* child : children_raw) {
                child->right_activate(session, fact, p_type);
            }
        }
        return;
    }

    if (p_type == PropagationType::ASSERT) {
        if (info.type == WindowType::TIME) {
            auto timestamp_of = [](Fact const* item) {
                auto ts = item ? item->get_field("timestamp") : std::nullopt;
                return ts && std::holds_alternative<int64_t>(*ts)
                    ? std::get<int64_t>(*ts)
                    : std::numeric_limits<int64_t>::max();
            };
            auto const fact_ts = session.fact_event_time(fact).value_or(timestamp_of(fact));
            auto position = std::upper_bound(
                mem.facts.begin(), mem.facts.end(), fact_ts,
                [&](int64_t timestamp, Fact const* item) {
                    return timestamp < session.fact_event_time(item).value_or(timestamp_of(item));
                });
            mem.facts.insert(position, fact);
        } else {
            mem.facts.push_back(fact);
        }
        evaluate_expiration(session);
        if (std::find(mem.facts.begin(), mem.facts.end(), fact) != mem.facts.end()) {
            for (auto* child : children_raw) {
                child->right_activate(session, fact, p_type);
            }
        }
    } else if (p_type == PropagationType::MODIFY) {
        evaluate_expiration(session);
        for (auto* child : children_raw) {
            child->right_activate(session, fact, p_type);
        }
    }
}

std::size_t WindowNode::evaluate_expiration(StatefulSession& session) {
    if (mem_slot < 0 || static_cast<size_t>(mem_slot) >= session.net_mem().window.size()) {
        throw std::runtime_error("WindowNode memory slot is not initialized");
    }
    auto& mem = session.net_mem().window[mem_slot];
    std::size_t expired_count = 0;

    if (info.type == WindowType::LENGTH) {
        while (mem.facts.size() > static_cast<size_t>(info.size)) {
            Fact* expired_fact = mem.facts.front();
            mem.facts.erase(mem.facts.begin());
            for (auto* child : children_raw) {
                child->right_activate(session, expired_fact, PropagationType::RETRACT);
            }
            ++expired_count;
        }
    } else if (info.type == WindowType::TIME) {
        if (session.is_event_time_mode() && !session.event_time_watermark()) {
            return expired_count;
        }
        int64_t current_time = session.event_time_watermark().value_or(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());

        auto it = mem.facts.begin();
        while (it != mem.facts.end()) {
            Fact* f = *it;
            // Eager eviction relying on an implicit "timestamp" field.
            auto event_ts = session.fact_event_time(f);
            auto ts_opt = f->get_field("timestamp");
            int64_t fact_ts = current_time;
            if (event_ts) {
                fact_ts = *event_ts;
            } else if (ts_opt && std::holds_alternative<int64_t>(*ts_opt)) {
                fact_ts = std::get<int64_t>(*ts_opt);
            }

            if (current_time - fact_ts > info.size) {
                for (auto* child : children_raw) {
                    child->right_activate(session, f, PropagationType::RETRACT);
                }
                it = mem.facts.erase(it);
                ++expired_count;
            } else {
                break;
            }
        }
    }
    return expired_count;
}

void WindowNode::print_node(std::ostream& os) const {
    os << "  \"" << id << "\" [label=\"WindowNode (" << id << ")\\n"
       << (info.type == WindowType::TIME ? "TIME " : "LENGTH ") << info.size
       << "\", shape=box3d, style=filled, fillcolor=lightblue];";
}
// --- UnnestNode ---
UnnestNode::UnnestNode(
    ParsedUnnest const& unnest_info,
    std::string target_fact_type,
    std::map<std::string, int> const& bindings,
    std::vector<ParsedConstraint> constraints,
    std::vector<std::optional<rulesforge::RuntimePredicateRef>> runtime_predicates) :
    ReteNode(NodeKind::Unnest),
    info(unnest_info),
    target_fact_type_(std::move(target_fact_type)),
    binding_to_token_idx(bindings),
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

    auto bind_it = binding_to_token_idx.find(info.source_binding);
    if (bind_it == binding_to_token_idx.end()) return;
    auto fact_at_depth = token.get_fact_at_depth(bind_it->second);
    if (!fact_at_depth) return;

    auto field_it = fact_at_depth->fields.find(info.source_field);
    if (field_it == fact_at_depth->fields.end()) return;

    std::vector<TokenWME const*> child_wmes;
    if (std::holds_alternative<FactList>(field_it->second)) {
        auto const& list = std::get<FactList>(field_it->second).facts;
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
    os << "  \"" << id << "\" [label=\"UnnestNode (" << id << ")\\nFrom: " << info.source_binding << "."
       << info.source_field << "\", shape=trapezium, style=filled, fillcolor=darksalmon];";
}

// --- EvalNode ---
EvalNode::EvalNode(rulesforge::ParsedEval eval,
                   std::map<std::string, int> bindings,
                   std::map<std::string, std::string> scalar_binding_fields) :
    ReteNode(NodeKind::Eval), source_(std::move(eval.source)) {
    if (auto const* call = std::get_if<rulesforge::NativeEvalCall>(&eval.body)) {
        eval_runtime_predicate_ = rulesforge::RuntimePredicateRef{
            rulesforge::RuntimePredicateBackend::Native,
            rulesforge::RuntimePredicateKind::External,
            0, CompareOp::None, TemporalOp::None, 0, call->predicate_name};
        arguments_.reserve(call->arguments.size());
        for (auto const& argument : call->arguments)
            arguments_.push_back(lower_lhs_argument(argument, &bindings,
                &scalar_binding_fields, nullptr, false));
    } else {
        expression_ = lower_lhs_expression(
            std::get<std::shared_ptr<ExpressionDescriptor>>(std::move(eval.body)),
            &bindings, &scalar_binding_fields, nullptr, false);
    }
}

void EvalNode::left_activate(StatefulSession& session, Token const& token) {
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
