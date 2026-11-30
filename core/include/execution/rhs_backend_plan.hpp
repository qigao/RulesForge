#ifndef RHS_BACKEND_PLAN_HPP
#define RHS_BACKEND_PLAN_HPP

#include "execution/cpp_rhs_action_plan_builder.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

struct ParsedRule;

namespace rulesforge {

struct RhsBackendCoverage {
    std::size_t rule_index = 0;
    std::string rule_name;
    bool has_program = false;
    bool compile_failed = false;
    std::size_t action_count = 0;
    std::size_t command_count = 0;
    std::size_t condition_count = 0;
    std::vector<std::string> lowering_errors;
};

struct RhsBackendPlanSummary {
    std::size_t rule_coverage_count = 0;
    std::size_t compiled_rule_count = 0;
    std::size_t compile_error_rule_count = 0;
    std::size_t command_count = 0;
    std::size_t condition_count = 0;
    std::vector<std::string> lowering_errors;
};

struct RhsCompiledCommandProgram {
    CppRhsActionScript script;
};

class RhsBackendPlan {
public:
    RhsBackendPlan(RhsBackendPlan const&) = delete;
    RhsBackendPlan& operator=(RhsBackendPlan const&) = delete;
    RhsBackendPlan(RhsBackendPlan&&) = delete;
    RhsBackendPlan& operator=(RhsBackendPlan&&) = delete;
    ~RhsBackendPlan();

    static std::unique_ptr<RhsBackendPlan> compile(std::vector<ParsedRule> const& rules);

    RhsBackendPlanSummary summary() const;
    std::string format_summary() const;
    std::string format_debug_dump() const;
    std::vector<RhsBackendCoverage> const& coverages() const { return coverages_; }
    RhsCompiledCommandProgram const* command_program_for_rule(std::size_t rule_index) const;

private:
    RhsBackendPlan() = default;

    std::vector<RhsBackendCoverage> coverages_;
    std::vector<std::unique_ptr<RhsCompiledCommandProgram>> command_programs_;
};

} // namespace rulesforge

#endif // RHS_BACKEND_PLAN_HPP
