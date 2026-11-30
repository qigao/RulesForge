#ifndef RHS_BACKEND_PLAN_HPP
#define RHS_BACKEND_PLAN_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

struct CompiledAction;
struct ParsedRule;

namespace rulesforge {

class ExpressionDescriptor;

enum class RhsMirStatus : int64_t {
    Done = 0,
    HostRequest = 1,
    WhileLimitExceeded = 2,
};

enum class RhsHostRequest : int64_t {
    ExecCommand = 0,
    EvalCondition = 1,
    EvalSwitchExpr = 2,
    EvalSwitchCase = 3,
    EnterFor = 4,
    BindForItem = 5,
    ExitFor = 6,
    EnterScope = 7,
    PopScopes = 8,
};

// Standard-layout execution frame shared between C++ host driver and MIR JIT code.
struct RhsMirFrame {
    static constexpr std::size_t kMaxLoopSlots = 64;

    int64_t continuation = 0;
    int64_t request = 0;
    int64_t index = 0;
    int64_t arg = 0;
    int64_t flag = 0;
    std::array<int64_t, kMaxLoopSlots> counters{};
};
static_assert(std::is_standard_layout_v<RhsMirFrame>);

using RhsMirEntry = int64_t (*)(RhsMirFrame*);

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
    RhsMirEntry entry = nullptr;
    std::vector<CompiledAction const*> commands;
    std::vector<ExpressionDescriptor const*> conditions;
    std::vector<CompiledAction const*> switch_actions;
    std::vector<CompiledAction const*> for_actions;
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
    struct MirState;

    RhsBackendPlan();

    // mir_state_ must outlive command_programs_ (members destroy in reverse order).
    std::unique_ptr<MirState> mir_state_;
    std::vector<RhsBackendCoverage> coverages_;
    std::vector<std::unique_ptr<RhsCompiledCommandProgram>> command_programs_;
};

} // namespace rulesforge

#endif // RHS_BACKEND_PLAN_HPP
