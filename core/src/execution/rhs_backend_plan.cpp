#include "execution/rhs_backend_plan.hpp"

#include "model/parsed_rule.hpp"
#include <algorithm>
#include <sstream>
#include <string>

namespace rulesforge {
namespace {

void add_unique_reason(std::vector<std::string>& reasons, char const* reason) {
    if (std::find(reasons.begin(), reasons.end(), reason) == reasons.end()) {
        reasons.emplace_back(reason);
    }
}

RhsBackendCoverage build_coverage(std::size_t rule_index,
                                  ParsedRule const& rule,
                                  std::unique_ptr<RhsCompiledCommandProgram>& command_program) {
    RhsBackendCoverage coverage;
    coverage.rule_index = rule_index;
    coverage.rule_name = rule.name;
    coverage.action_count = rule.compiled_actions.size();

    if (rule.rhs_code.empty() || rule.compiled_actions.empty()) {
        return coverage;
    }

    std::string build_reason;
    auto compiled_program = std::make_unique<RhsCompiledCommandProgram>();
    if (!CppRhsActionPlanBuilder::build(
            rule.compiled_actions, compiled_program->script, &build_reason, false)) {
        coverage.compile_failed = true;
        if (!build_reason.empty()) {
            add_unique_reason(coverage.lowering_errors, build_reason.c_str());
        }
        add_unique_reason(coverage.lowering_errors, "rhs_lowering_failed");
        return coverage;
    }

    coverage.has_program = true;
    coverage.command_count = compiled_program->script.command_actions.size()
        + compiled_program->script.for_actions.size()
        + compiled_program->script.while_actions.size();
    coverage.condition_count = compiled_program->script.condition_actions.size();
    command_program = std::move(compiled_program);
    return coverage;
}

} // namespace

RhsBackendPlan::~RhsBackendPlan() = default;

std::unique_ptr<RhsBackendPlan> RhsBackendPlan::compile(std::vector<ParsedRule> const& rules) {
    auto plan = std::unique_ptr<RhsBackendPlan>(new RhsBackendPlan());

    plan->coverages_.reserve(rules.size());
    plan->command_programs_.reserve(rules.size());
    for (std::size_t index = 0; index < rules.size(); ++index) {
        std::unique_ptr<RhsCompiledCommandProgram> command_program;
        auto coverage = build_coverage(index, rules[index], command_program);
        plan->coverages_.push_back(std::move(coverage));
        plan->command_programs_.push_back(std::move(command_program));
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
