#ifndef RHS_BACKEND_PLAN_HPP
#define RHS_BACKEND_PLAN_HPP

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

struct CompiledAction;
struct ParsedRule;

namespace rulesforge {

class ExpressionDescriptor;
inline constexpr std::size_t kRhsMaxNestingDepth = 64;

enum class RhsHostRequest : int64_t {
    ExecCommand = 0,
    EvalCondition = 1,
    EnterScope = 2,
    LeaveScope = 3,
};

enum class RhsOp : uint8_t {
    ExecCommand = 0,
    EvalCondition = 1,
    JumpIfFalse = 2,
    Jump = 3,
    EnterScope = 4,
    LeaveScope = 5,
    Return = 6,
};

struct RhsInsn {
    RhsOp op = RhsOp::Return;
    uint32_t arg = 0;
};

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
    bool compiled = false;
    std::vector<RhsInsn> instructions;
    std::vector<CompiledAction const*> commands;
    std::vector<ExpressionDescriptor const*> conditions;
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
    friend uint64_t write_rhs_wasm_c(std::ostream&, std::vector<ParsedRule> const&);

    struct WasmOutput;

    RhsBackendPlan();
    static std::unique_ptr<RhsBackendPlan> compile_impl(std::vector<ParsedRule> const& rules,
                                                       WasmOutput* wasm);

    std::vector<RhsBackendCoverage> coverages_;
    std::vector<std::unique_ptr<RhsCompiledCommandProgram>> command_programs_;
};

} // namespace rulesforge

#endif // RHS_BACKEND_PLAN_HPP
