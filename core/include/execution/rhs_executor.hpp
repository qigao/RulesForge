#ifndef RHS_EXECUTOR_HPP
#define RHS_EXECUTOR_HPP

#include "model/rhs_actions.hpp"
#include "model/token.hpp"
#include "expression_descriptor.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class INetworkCallback;

namespace rulesforge {

struct RhsCompiledCommandProgram;
class ScriptInvoker;

/**
     * @brief RHS transaction executor driven by MIR-JIT compiled RHS control flow.
     *
     * The executor resolves facts and commits or rolls back RulesForge working-memory side effects
     * at the transaction boundary.
     */
class RhsExecutor {
public:
    explicit RhsExecutor(INetworkCallback& callback);
    ~RhsExecutor();
    void set_script_invoker(ScriptInvoker *scripts) { scripts_ = scripts; }

    /**
     * @brief Execute a MIR-JIT compiled RHS command program.
     * @param command_program MIR-JIT action program built by RhsBackendPlan
     * @param token Current token with matched facts
     * @param bindings Branch-specific fact/field access layout
     * @param rule_name Name of the rule (for error messages)
     */
    void execute(RhsCompiledCommandProgram const& command_program,
                 ::Token& token,
                 RhsBindingLayout const& bindings,
                 std::string const& rule_name);

private:
    void execute_command(CompiledAction const& action);
    void execute_update(CompiledAction const& action);
    ::Fact* build_rhs_fact(CompiledAction const& action);
    void execute_insert(CompiledAction const& action);
    void execute_insert_logical(CompiledAction const& action);
    void execute_retract(CompiledAction const& action);
    void execute_halt(CompiledAction const& action);
    void execute_set_focus(CompiledAction const& action);
    std::vector<::Fact*> collect_for_items(CompiledAction const& action);

    std::optional<ConstraintValue> evaluate_scalar_value(ExpressionDescriptor const& expression);
    std::optional<bool> evaluate_simple_rhs_condition(rulesforge::ExpressionDescriptor const& expr);
    ConstraintValue evaluate_assignment(FieldAssignment const& assign);
    ConstraintValue read_reference(BindingAddress address, std::string const& binding,
                                   std::string const& field,
                                   std::vector<PathSegment> const& path,
                                   bool bare_fact_identity);
    ::Fact* get_bound_fact(BindingAddress address);
    std::optional<ConstraintValue> get_global_value(std::string const& name) const;

    INetworkCallback& callback_;
    ::Token* current_token_ = nullptr;
    RhsBindingLayout const* bindings_ = nullptr;
    std::map<BindingId, ::Fact*> temp_bindings_;  // FOR loop iteration vars
    std::string current_rule_name_;
    ScriptInvoker *scripts_ = nullptr;
    std::map<BindingId, ConstraintValue> script_results_;
};

namespace rhs_prof {
struct Stats {
    uint64_t evaluate_assignment_us = 0;
    uint64_t condition_eval_us = 0;
    uint64_t update_action_us = 0;
    uint64_t insert_action_us = 0;
    uint64_t retract_action_us = 0;
    uint64_t cpp_action_plan_exec_count = 0;
    uint64_t cpp_action_plan_error_count = 0;
    uint64_t expression_exec_count = 0;
    uint64_t expression_error_count = 0;
};

void reset_stats();
Stats get_stats();
}  // namespace rhs_prof

} // namespace rulesforge

#endif // RHS_EXECUTOR_HPP
