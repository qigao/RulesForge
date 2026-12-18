#include "execution/rhs_backend_plan.hpp"
#include "execution/rhs_wasm_codegen.hpp"

#include "model/parsed_rule.hpp"
#include "model/rhs_actions.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rulesforge {

uint64_t write_rhs_bytecode_module_c(
    std::ostream&,
    std::vector<std::pair<std::size_t, RhsCompiledCommandProgram const*>> const&);

struct RhsBackendPlan::WasmOutput {
    std::ostream& source;
    uint64_t fingerprint = 0;
};

namespace {

constexpr std::size_t kMaxContinuations = 65536;

bool is_linear_command_action(CompiledAction const& action) {
    switch (action.type) {
        case RhsActionType::CALL:
        case RhsActionType::UPDATE:
        case RhsActionType::INSERT:
        case RhsActionType::INSERT_LOGICAL:
        case RhsActionType::RETRACT:
        case RhsActionType::HALT:
        case RhsActionType::SET_FOCUS:
            return true;
        case RhsActionType::IF:
            return false;
    }
    return false;
}

bool block_has_script_call(std::vector<CompiledAction> const& actions) {
    return std::any_of(actions.begin(), actions.end(), [](CompiledAction const& action) {
        return action.type == RhsActionType::CALL || block_has_script_call(action.then_actions) ||
               block_has_script_call(action.else_actions);
    });
}

void add_unique_reason(std::vector<std::string>& reasons, char const* reason) {
    if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end()) {
        reasons.emplace_back(reason);
    }
}

struct ValidationStats {
    std::size_t command_count = 0;
    std::size_t condition_count = 0;
    std::size_t continuation_budget = 1;
};

bool add_budget(ValidationStats& stats, std::size_t delta, std::string& reason_out) {
    if (delta > kMaxContinuations || stats.continuation_budget > kMaxContinuations - delta) {
        reason_out = "rhs_action_limit_exceeded";
        return false;
    }
    stats.continuation_budget += delta;
    return true;
}

bool validate_actions(std::vector<CompiledAction> const& actions,
                      std::size_t depth,
                      ValidationStats& stats,
                      std::string& reason_out) {
    if (depth > kRhsMaxNestingDepth) {
        reason_out = "rhs_nesting_limit_exceeded";
        return false;
    }

    for (CompiledAction const& action : actions) {
        if (is_linear_command_action(action)) {
            ++stats.command_count;
            if (!add_budget(stats, 1, reason_out)) return false;
            continue;
        }

        if (action.type == RhsActionType::IF) {
            if (!action.condition) {
                reason_out = "condition_missing";
                return false;
            }
            ++stats.condition_count;
            if (!add_budget(stats, 5, reason_out)) return false;
            if (!validate_actions(action.then_actions, depth + 1, stats, reason_out)) {
                return false;
            }
            if (!validate_actions(action.else_actions, depth + 1, stats, reason_out)) {
                return false;
            }
            continue;
        }

        reason_out = "control_flow_unsupported";
        return false;
    }

    return true;
}

class RuleBytecodeCompiler {
public:
    explicit RuleBytecodeCompiler(RhsCompiledCommandProgram& program)
        : program_(program) {}

    void compile(std::vector<CompiledAction> const& root_actions) {
        emit_actions(root_actions);
        program_.instructions.push_back({RhsOp::Return, 0});
        program_.compiled = true;
    }

private:
    void emit_scoped_block(std::vector<CompiledAction> const& actions) {
        bool const needs_scope = block_has_script_call(actions);
        if (needs_scope) program_.instructions.push_back({RhsOp::EnterScope, 0});
        emit_actions(actions);
        if (needs_scope) program_.instructions.push_back({RhsOp::LeaveScope, 0});
    }

    void emit_actions(std::vector<CompiledAction> const& actions) {
        for (CompiledAction const& action : actions) {
            if (is_linear_command_action(action)) {
                uint32_t const cmd_idx = static_cast<uint32_t>(program_.commands.size());
                program_.commands.push_back(&action);
                program_.instructions.push_back({RhsOp::ExecCommand, cmd_idx});
                continue;
            }

            if (action.type == RhsActionType::IF) {
                uint32_t const cond_idx = static_cast<uint32_t>(program_.conditions.size());
                program_.conditions.push_back(action.condition.get());
                program_.instructions.push_back({RhsOp::EvalCondition, cond_idx});

                std::size_t const jmp_false_pc = program_.instructions.size();
                program_.instructions.push_back({RhsOp::JumpIfFalse, 0});

                emit_scoped_block(action.then_actions);

                if (action.else_actions.empty()) {
                    program_.instructions[jmp_false_pc].arg =
                        static_cast<uint32_t>(program_.instructions.size());
                } else {
                    std::size_t const jmp_end_pc = program_.instructions.size();
                    program_.instructions.push_back({RhsOp::Jump, 0});
                    program_.instructions[jmp_false_pc].arg =
                        static_cast<uint32_t>(program_.instructions.size());
                    emit_scoped_block(action.else_actions);
                    program_.instructions[jmp_end_pc].arg =
                        static_cast<uint32_t>(program_.instructions.size());
                }
                continue;
            }
        }
    }

    RhsCompiledCommandProgram& program_;
};

} // namespace

RhsBackendPlan::RhsBackendPlan() = default;
RhsBackendPlan::~RhsBackendPlan() = default;

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile(std::vector<ParsedRule> const& rules) {
    return compile_impl(rules, nullptr);
}

uint64_t write_rhs_wasm_c(std::ostream& output, std::vector<ParsedRule> const& rules) {
    RhsBackendPlan::WasmOutput wasm{output};
    RhsBackendPlan::compile_impl(rules, &wasm);
    return wasm.fingerprint;
}

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile_impl(std::vector<ParsedRule> const& rules,
                                                             WasmOutput* wasm) {
    auto plan = std::unique_ptr<RhsBackendPlan>(new RhsBackendPlan());

    plan->coverages_.reserve(rules.size());
    plan->command_programs_.reserve(rules.size());

    std::vector<std::pair<std::size_t, RhsCompiledCommandProgram const*>> compiled_programs;
    compiled_programs.reserve(rules.size());

    for (std::size_t index = 0; index < rules.size(); ++index) {
        auto const& rule = rules[index];
        RhsBackendCoverage coverage;
        coverage.rule_index = index;
        coverage.rule_name = rule.name;
        coverage.action_count = rule.compiled_actions.size();

        if (rule.compiled_actions.empty()) {
            plan->coverages_.push_back(std::move(coverage));
            plan->command_programs_.push_back(nullptr);
            continue;
        }

        ValidationStats stats;
        std::string reason;
        if (!validate_actions(rule.compiled_actions, 0, stats, reason)) {
            if (wasm) {
                throw std::runtime_error("Cannot lower RHS for rule '" + rule.name + "': " + reason);
            }
            coverage.compile_failed = true;
            if (!reason.empty()) {
                add_unique_reason(coverage.lowering_errors, reason.c_str());
            }
            add_unique_reason(coverage.lowering_errors, "rhs_lowering_failed");
            plan->coverages_.push_back(std::move(coverage));
            plan->command_programs_.push_back(nullptr);
            continue;
        }

        auto program = std::make_unique<RhsCompiledCommandProgram>();
        RuleBytecodeCompiler(*program).compile(rule.compiled_actions);

        coverage.has_program = true;
        coverage.command_count = stats.command_count;
        coverage.condition_count = stats.condition_count;
        plan->coverages_.push_back(std::move(coverage));
        compiled_programs.emplace_back(index, program.get());
        plan->command_programs_.push_back(std::move(program));
    }

    if (compiled_programs.empty()) {
        if (wasm) throw std::runtime_error("The rule pack has no RHS actions");
        return plan;
    }

    if (wasm) {
        wasm->fingerprint = write_rhs_bytecode_module_c(wasm->source, compiled_programs);
    }

    return plan;
}

RhsCompiledCommandProgram const* RhsBackendPlan::command_program_for_rule(std::size_t rule_index) const {
    if (rule_index >= command_programs_.size()) {
        return nullptr;
    }
    return command_programs_[rule_index].get();
}

RhsBackendPlanSummary RhsBackendPlan::summary() const {
    RhsBackendPlanSummary result;
    result.rule_coverage_count = coverages_.size();

    for (auto const& coverage : coverages_) {
        if (coverage.has_program) {
            ++result.compiled_rule_count;
        } else if (coverage.compile_failed) {
            ++result.compile_error_rule_count;
        }
        result.command_count += coverage.command_count;
        result.condition_count += coverage.condition_count;
        for (auto const& reason : coverage.lowering_errors) {
            if (std::find(result.lowering_errors.begin(), result.lowering_errors.end(), reason)
                == result.lowering_errors.end()) {
                result.lowering_errors.push_back(reason);
            }
        }
    }

    return result;
}

std::string RhsBackendPlan::format_summary() const {
    auto const s = summary();
    std::ostringstream out;
    out << "RHS plan summary: rules=" << s.rule_coverage_count
        << ", compiled_rules=" << s.compiled_rule_count
        << ", compile_error_rules=" << s.compile_error_rule_count
        << ", commands=" << s.command_count
        << ", conditions=" << s.condition_count
        << ", lowering_errors=";
    if (s.lowering_errors.empty()) {
        out << "none";
    } else {
        for (std::size_t index = 0; index < s.lowering_errors.size(); ++index) {
            if (index != 0) out << "|";
            out << s.lowering_errors[index];
        }
    }
    return out.str();
}

std::string RhsBackendPlan::format_debug_dump() const {
    std::ostringstream out;
    out << format_summary() << "\n";
    out << "RHS plan coverage:\n";
    if (coverages_.empty()) {
        out << "  none\n";
        return out.str();
    }

    for (auto const& coverage : coverages_) {
        out << "  rule[" << coverage.rule_index << "] \"" << coverage.rule_name << "\""
            << ": compiled=" << (coverage.has_program ? "true" : "false")
            << ", actions=" << coverage.action_count
            << ", commands=" << coverage.command_count
            << ", conditions=" << coverage.condition_count
            << ", lowering_errors=";
        if (coverage.lowering_errors.empty()) {
            out << "none";
        } else {
            for (std::size_t index = 0; index < coverage.lowering_errors.size(); ++index) {
                if (index != 0) out << "|";
                out << coverage.lowering_errors[index];
            }
        }
        out << "\n";
    }

    return out.str();
}

} // namespace rulesforge
