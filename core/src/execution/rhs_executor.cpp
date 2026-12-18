#include "execution/rhs_executor.hpp"
#include "script/script_invoker.hpp"
#include "runtime/i_network_callback.hpp"
#include "execution/rhs_backend_plan.hpp"
#include "execution/rhs_runner.hpp"
#include "runtime/stateful_session.hpp"
#include "execution/scalar_function.hpp"
#include "expression_descriptor.hpp"
#include "diagnostics/logging_control.hpp"
#include "diagnostics/exceptions.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <variant>
#include <optional>
#include <vector>
#include <string>

namespace rulesforge {
namespace {
static std::atomic<bool> g_timing_enabled{false};
static std::atomic<uint64_t> g_eval_assignment_us{0};
static std::atomic<uint64_t> g_condition_eval_us{0};
static std::atomic<uint64_t> g_update_action_us{0};
static std::atomic<uint64_t> g_insert_action_us{0};
static std::atomic<uint64_t> g_retract_action_us{0};
static std::atomic<uint64_t> g_cpp_action_plan_exec_count{0};
static std::atomic<uint64_t> g_cpp_action_plan_error_count{0};
static std::atomic<uint64_t> g_expression_exec_count{0};
static std::atomic<uint64_t> g_expression_error_count{0};

class ScopedUsTimer {
public:
    explicit ScopedUsTimer(std::atomic<uint64_t>& target) noexcept
        : target_(target), enabled_(g_timing_enabled.load(std::memory_order_relaxed)) {
        if (enabled_) {
            start_ = std::chrono::steady_clock::now();
        }
    }
    ~ScopedUsTimer() {
        if (!enabled_) return;
        auto end = std::chrono::steady_clock::now();
        target_.fetch_add(
            static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start_).count()),
            std::memory_order_relaxed);
    }

private:
    std::atomic<uint64_t>& target_;
    bool enabled_;
    std::chrono::steady_clock::time_point start_{};
};

std::optional<ConstraintValue> resolve_value_field(ConstraintValue const& value, std::string const& field_name) {
    if (field_name == "this") return value;

    if (auto const* tl = std::get_if<std::shared_ptr<TypedList>>(&value)) {
        if (*tl && field_name == "size") return static_cast<int64_t>((*tl)->values.size());
        return std::nullopt;
    }

    if (auto const* vs = std::get_if<std::shared_ptr<ValueSet>>(&value)) {
        if (*vs && field_name == "size") return static_cast<int64_t>((*vs)->values.size());
        return std::nullopt;
    }

    if (auto const* vm = std::get_if<std::shared_ptr<ValueMap>>(&value)) {
        if (!*vm) return std::nullopt;
        if (field_name == "size") return static_cast<int64_t>((*vm)->entries.size());
        auto it = (*vm)->entries.find(ConstraintValue{field_name});
        if (it != (*vm)->entries.end()) return it->second;
        return std::nullopt;
    }

    return std::nullopt;
}

}  // namespace

namespace rhs_prof {
void reset_stats() {
    g_eval_assignment_us.store(0, std::memory_order_relaxed);
    g_condition_eval_us.store(0, std::memory_order_relaxed);
    g_update_action_us.store(0, std::memory_order_relaxed);
    g_insert_action_us.store(0, std::memory_order_relaxed);
    g_retract_action_us.store(0, std::memory_order_relaxed);
    g_cpp_action_plan_exec_count.store(0, std::memory_order_relaxed);
    g_cpp_action_plan_error_count.store(0, std::memory_order_relaxed);
    g_expression_exec_count.store(0, std::memory_order_relaxed);
    g_expression_error_count.store(0, std::memory_order_relaxed);
}

Stats get_stats() {
    Stats s;
    s.evaluate_assignment_us = g_eval_assignment_us.load(std::memory_order_relaxed);
    s.condition_eval_us = g_condition_eval_us.load(std::memory_order_relaxed);
    s.update_action_us = g_update_action_us.load(std::memory_order_relaxed);
    s.insert_action_us = g_insert_action_us.load(std::memory_order_relaxed);
    s.retract_action_us = g_retract_action_us.load(std::memory_order_relaxed);
    s.cpp_action_plan_exec_count = g_cpp_action_plan_exec_count.load(std::memory_order_relaxed);
    s.cpp_action_plan_error_count = g_cpp_action_plan_error_count.load(std::memory_order_relaxed);
    s.expression_exec_count = g_expression_exec_count.load(std::memory_order_relaxed);
    s.expression_error_count = g_expression_error_count.load(std::memory_order_relaxed);
    return s;
}

void set_timing_enabled(bool enabled) noexcept {
    g_timing_enabled.store(enabled, std::memory_order_relaxed);
}

bool is_timing_enabled() noexcept {
    return g_timing_enabled.load(std::memory_order_relaxed);
}
}  // namespace rhs_prof

RhsExecutor::RhsExecutor(INetworkCallback& callback)
    : callback_(callback) {}

RhsExecutor::~RhsExecutor() = default;

void RhsExecutor::execute(RhsCompiledCommandProgram const& command_program,
                          ::Token& token,
                          RhsBindingLayout const& bindings,
                          std::string const& rule_name,
                          std::size_t rule_index) {
    current_token_ = &token;
    bindings_ = &bindings;
    current_rule_name_ = rule_name;
    script_results_.clear();
    if (scripts_) scripts_->begin_rhs();
    struct ScriptFrame {
        ScriptInvoker *scripts;
        std::map<BindingId, ConstraintValue>& results;
        ~ScriptFrame() { results.clear(); if (scripts) scripts->end_rhs(); }
    } script_frame{scripts_, script_results_};

    callback_.begin_rhs_transaction();
    bool committed = false;

    try {
        std::vector<std::map<BindingId, ConstraintValue>> scope_stack;
        auto request = [&](RhsHostRequest kind, int64_t index) -> int32_t {
            switch (kind) {
                case RhsHostRequest::ExecCommand: {
                    auto const idx = static_cast<std::size_t>(index);
                    if (index < 0 || static_cast<uint64_t>(index) >= command_program.commands.size()) {
                        throw std::logic_error("MIR RHS command index out of range");
                    }
                    execute_command(*command_program.commands[idx]);
                    return 0;
                }
                case RhsHostRequest::EvalCondition: {
                    auto const idx = static_cast<std::size_t>(index);
                    if (index < 0 || static_cast<uint64_t>(index) >= command_program.conditions.size()) {
                        throw std::logic_error("MIR RHS condition index out of range");
                    }
                    auto const& cond = *command_program.conditions[idx];
                    bool const timing = g_timing_enabled.load(std::memory_order_relaxed);
                    std::chrono::steady_clock::time_point t0{};
                    if (timing) t0 = std::chrono::steady_clock::now();
                    auto simple_value = evaluate_simple_rhs_condition(cond);
                    if (!simple_value) {
                        g_expression_error_count.fetch_add(1, std::memory_order_relaxed);
                        throw std::runtime_error("RHS if condition has no scalar value: "
                            + cond.expression_string());
                    }
                    if (timing) {
                        auto t1 = std::chrono::steady_clock::now();
                        g_condition_eval_us.fetch_add(
                            static_cast<uint64_t>(
                                std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()),
                            std::memory_order_relaxed);
                    }
                    g_expression_exec_count.fetch_add(1, std::memory_order_relaxed);
                    return *simple_value ? 1 : 0;
                }
                case RhsHostRequest::EnterScope: {
                    if (scope_stack.size() == kRhsMaxNestingDepth)
                        throw std::length_error("RHS scope limit exceeded");
                    scope_stack.push_back(script_results_);
                    return 0;
                }
                case RhsHostRequest::LeaveScope: {
                    if (scope_stack.empty()) {
                        throw std::logic_error("MIR RHS scope stack underflow");
                    }
                    script_results_.swap(scope_stack.back());
                    scope_stack.pop_back();
                    return 0;
                }
                default:
                    throw std::logic_error("Invalid MIR RHS host request");
            }
        };

        if (runner_) {
            runner_->execute(rule_index, request);
        } else {
            if (!command_program.compiled) {
                g_cpp_action_plan_error_count.fetch_add(1, std::memory_order_relaxed);
                throw std::runtime_error("RHS bytecode program is not compiled");
            }
            auto const& insns = command_program.instructions;
            int32_t cond_flag = 0;
            for (std::size_t pc = 0; pc < insns.size(); ) {
                auto const insn = insns[pc++];
                switch (insn.op) {
                    case RhsOp::ExecCommand:
                        request(RhsHostRequest::ExecCommand, static_cast<int64_t>(insn.arg));
                        break;
                    case RhsOp::EvalCondition:
                        cond_flag = request(RhsHostRequest::EvalCondition, static_cast<int64_t>(insn.arg));
                        break;
                    case RhsOp::JumpIfFalse:
                        if (!cond_flag) pc = insn.arg;
                        break;
                    case RhsOp::Jump:
                        pc = insn.arg;
                        break;
                    case RhsOp::EnterScope:
                        request(RhsHostRequest::EnterScope, 0);
                        break;
                    case RhsOp::LeaveScope:
                        request(RhsHostRequest::LeaveScope, 0);
                        break;
                    case RhsOp::Return:
                        pc = insns.size();
                        break;
                }
            }
        }
        if (!scope_stack.empty()) throw std::logic_error("Unclosed RHS scope");

        callback_.end_rhs_transaction(true);
        committed = true;
        g_cpp_action_plan_exec_count.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
        if (!committed) {
            callback_.end_rhs_transaction(false);
        }
        current_token_ = nullptr;
        bindings_ = nullptr;
        current_rule_name_.clear();
        throw;
    }

    current_token_ = nullptr;
    bindings_ = nullptr;
    current_rule_name_.clear();
}

void RhsExecutor::execute_command(CompiledAction const& action) {
    switch (action.type) {
        case RhsActionType::CALL: {
            if (!scripts_ || action.script_binding_index == SIZE_MAX)
                throw std::runtime_error("Script binding unavailable: " + action.script_binding);
            std::vector<ConstraintValue> arguments;
            arguments.reserve(action.script_arguments.size());
            for (auto const& arg : action.script_arguments) arguments.push_back(evaluate_assignment(arg));
            auto value = scripts_->invoke(action.script_binding_index, arguments);
            if (!script_results_.emplace(action.script_result_id, std::move(value)).second)
                throw std::runtime_error("Duplicate script result variable");
            break;
        }
        case RhsActionType::UPDATE:
            execute_update(action);
            break;
        case RhsActionType::INSERT:
            execute_insert(action);
            break;
        case RhsActionType::INSERT_LOGICAL:
            execute_insert_logical(action);
            break;
        case RhsActionType::RETRACT:
            execute_retract(action);
            break;
        case RhsActionType::HALT:
            execute_halt(action);
            break;
        case RhsActionType::SET_FOCUS:
            execute_set_focus(action);
            break;
        default:
            throw std::logic_error("Non-command action dispatched to MIR RHS command host");
    }
}

void RhsExecutor::execute_update(CompiledAction const& action) {
    ScopedUsTimer timer(g_update_action_us);
    auto fact = get_bound_fact(action.target_address);
    if (!fact) {
        throw std::runtime_error("RHS update target '" + action.target_var + "' not found");
    }

    auto field_key = [](FieldAssignment const& assign) {
        return assign.field_key.empty() ? std::string_view(assign.field_name) : assign.field_key;
    };
    auto prepare = [&](FieldAssignment const& assign) {
        ConstraintValue value = evaluate_assignment(assign);
        callback_.prepare_rhs_update(*fact, field_key(assign), value);
        return value;
    };

    rulesforge::ModifiedFieldsHint changed_fields;
    auto apply = [&](FieldAssignment const& assign, ConstraintValue value) {
        auto const key = field_key(assign);
        auto current = fact->fields.find(key);
        if (current != fact->fields.end() && current->second == value) {
            return;
        }
        if (current == fact->fields.end() && fact->is_native_backed()) {
            if (auto native_cur = fact->read_native_field(key); native_cur && *native_cur == value) {
                return;
            }
        }
        if (changed_fields.count == 0) {
            callback_.track_rhs_update_snapshot(*fact);
        }
        if (current == fact->fields.end()) {
            fact->fields[rulesforge::InternedString(key)] = std::move(value);
        } else if (assign.has_precomputed_literal && std::holds_alternative<std::string>(value) &&
                   std::holds_alternative<std::string>(current->second)) {
            std::get<std::string>(current->second) = std::get<std::string>(value);
        } else {
            current->second = std::move(value);
        }
        changed_fields.add(assign.field_name);
    };

    if (action.assignments.size() == 1) {
        auto const& assignment = action.assignments.front();
        apply(assignment, prepare(assignment));
    } else {
        // Evaluate and validate every assignment before the first write.
        std::vector<ConstraintValue> values;
        values.reserve(action.assignments.size());
        for (auto const& assignment : action.assignments) {
            values.push_back(prepare(assignment));
        }
        for (size_t i = 0; i < values.size(); ++i) {
            apply(action.assignments[i], std::move(values[i]));
        }
    }

    if (changed_fields.count != 0) {
        callback_.propagate_modify(fact, changed_fields.overflow ? nullptr : &changed_fields);
    }
}

::Fact* RhsExecutor::build_rhs_fact(CompiledAction const& action) {
    auto* fact = callback_.create_fact(action.target_type);
    for (auto const& assignment : action.assignments) {
        auto const key = assignment.field_key.empty()
            ? std::string_view(assignment.field_name) : assignment.field_key;
        fact->fields[rulesforge::InternedString(key)] = evaluate_assignment(assignment);
    }
    return fact;
}

void RhsExecutor::execute_insert(CompiledAction const& action) {
    ScopedUsTimer timer(g_insert_action_us);
    callback_.add_rhs_fact(build_rhs_fact(action));
}

void RhsExecutor::execute_insert_logical(CompiledAction const& action) {
    callback_.logical_insert(*current_token_, build_rhs_fact(action));
}

void RhsExecutor::execute_retract(CompiledAction const& action) {
    ScopedUsTimer timer(g_retract_action_us);
    auto fact = get_bound_fact(action.target_address);
    if (!fact) {
        throw std::runtime_error("RHS retract target '" + action.target_var + "' not found");
    }

    callback_.retract_fact(fact);
}

void RhsExecutor::execute_halt(CompiledAction const& action) {
    callback_.halt();
}

void RhsExecutor::execute_set_focus(CompiledAction const& action) {
    callback_.set_focus(action.focus_group);
}

std::optional<ConstraintValue> RhsExecutor::evaluate_scalar_value(ExpressionDescriptor const& expression) {
    try {
        return expression.evaluate([](void* owner, ExpressionDescriptor::Variable const& access)
            -> std::optional<ConstraintValue> {
            return static_cast<RhsExecutor*>(owner)->read_reference(
                access.rhs_address, access.binding, access.field, access.path, false);
        }, this);
    } catch (std::logic_error const& error) {
        // Internal scalar type/domain errors become the existing RHS runtime
        // error contract. The transaction owner still performs the rollback.
        throw ReteExecutionException(error.what(), current_rule_name_);
    }
}

std::optional<bool> RhsExecutor::evaluate_simple_rhs_condition(ExpressionDescriptor const& expression) {
    auto value = evaluate_scalar_value(expression);
    if (!value) return std::nullopt;
    return ExpressionDescriptor::truthy(*value);
}

ConstraintValue RhsExecutor::evaluate_assignment(FieldAssignment const& assign) {
    if (assign.has_precomputed_literal) {
        return assign.precomputed_literal;
    }

    ScopedUsTimer timer(g_eval_assignment_us);
    switch (assign.type) {
        case RhsValueType::NUMERIC:
            if (assign.numeric_expr) {
                if (auto simple_value = evaluate_scalar_value(*assign.numeric_expr)) {
                    return *simple_value;
                }
                g_expression_error_count.fetch_add(1, std::memory_order_relaxed);
                throw std::runtime_error("RHS numeric expression has no scalar value: "
                                         + assign.numeric_expr->expression_string());
            }
            throw std::runtime_error("RHS numeric assignment is missing an expression");

        case RhsValueType::STRING:
            return assign.string_literal;

        case RhsValueType::BOOLEAN:
            return assign.string_literal == "true";

        case RhsValueType::VAR_REF:
            return read_reference(assign.ref_address, assign.ref_binding, assign.ref_field,
                                  assign.ref_path, assign.var_ref == assign.ref_binding);
    }
    throw std::logic_error("Unhandled RhsValueType in RHS assignment evaluation");
}

ConstraintValue RhsExecutor::read_reference(
    BindingAddress address, std::string const& binding, std::string const& field,
    std::vector<PathSegment> const& path, bool bare_fact_identity) {
    Fact const* fact = nullptr;
    std::optional<ConstraintValue> value;
    switch (address.source) {
        case BindingSource::Match: {
            auto const& slot = bindings_->at(address.id);
            fact = current_token_->get_fact_at_depth(slot.depth);
            if (!fact) throw std::runtime_error("RHS binding owner missing: " + binding);
            if (!slot.field.empty()) {
                value = fact->get_field(slot.field);
                fact = nullptr;
            }
            break;
        }
        case BindingSource::ScriptResult:
            value = script_results_.at(address.id);
            break;
        case BindingSource::Unresolved:
            throw std::logic_error("Unresolved RHS binding reached execution: " + binding);
    }
    if (fact) {
        if (field == "this") {
            if (bare_fact_identity) return static_cast<int64_t>(fact->id);
            return NilValue{};
        }
        auto result = fact->get_field(path);
        if (result) return *result;
    } else if (value) {
        if (field == "this") return *value;
        auto result = resolve_value_field(*value, field);
        if (result) return *result;
    }
    throw std::runtime_error("RHS binding value not found: " + binding + "." + field);
}

::Fact* RhsExecutor::get_bound_fact(BindingAddress address) {
    switch (address.source) {
        case BindingSource::Match: {
            auto const& slot = bindings_->at(address.id);
            if (!slot.field.empty()) throw std::logic_error("Field binding used as fact");
            return current_token_->get_fact_at_depth(slot.depth);
        }
        default:
            throw std::logic_error("Non-fact binding reached fact access");
    }
}

} // namespace rulesforge
