#include "rhs_parser.hpp"
#include "expression_descriptor.hpp"

namespace rulesforge {
namespace {

class BindingValidator {
public:
    BindingValidator(RhsBindingScope const& bindings,
                     std::unordered_set<std::string> const& occupied_bindings,
                     std::unordered_set<std::string> const& globals)
        : bindings_(bindings), occupied_bindings_(occupied_bindings), globals_(globals) {}

    std::optional<StructuredError> validate(std::vector<CompiledAction> const& actions) {
        visit_actions(actions);
        return std::move(error_);
    }

private:
    bool fail(CompiledAction const& action, std::string message) {
        if (!error_) {
            error_ = StructuredError{.line = action.source_line, .column = action.source_column,
                                     .message = std::move(message)};
        }
        return false;
    }

    bool is_fact(std::string const& name) const {
        if (locals_.contains(name)) return true;
        auto const it = bindings_.find(name);
        return it != bindings_.end() && it->second != BindingKind::Field;
    }

    bool is_value(std::string const& name) const {
        return bindings_.contains(name) || locals_.contains(name) ||
            globals_.contains(name) || results_.contains(name);
    }

    bool check_fact(CompiledAction const& action, std::string const& name) {
        return is_fact(name) || fail(action, "RHS uses undeclared variable '" + name + "'");
    }

    bool check_mutation_target(CompiledAction const& action, std::string const& name) {
        if (locals_.contains(name)) return true;
        auto const it = bindings_.find(name);
        if (it == bindings_.end())
            return fail(action, "RHS uses undeclared variable '" + name + "'");
        if (it->second != BindingKind::Fact)
            return fail(action, "RHS mutation requires a fact binding, not read-only binding '" + name + "'");
        return true;
    }

    bool check_value(CompiledAction const& action, std::string const& ref) {
        if (ref.empty() || ref.front() != '$') return true;
        auto const name = ref.substr(0, ref.find('.'));
        return is_value(name) || fail(action, "RHS uses undeclared variable '" + name + "'");
    }

    bool check_expression(CompiledAction const& action,
                          std::shared_ptr<ExpressionDescriptor> const& expr) {
        if (expr) {
            for (auto const& variable : expr->variables()) {
                if (!check_value(action, variable)) return false;
            }
        }
        return true;
    }

    bool check_assignment(CompiledAction const& action, FieldAssignment const& value) {
        if (value.type == RhsValueType::VAR_REF && !check_value(action, value.var_ref))
            return false;
        return check_expression(action, value.numeric_expr);
    }

    bool visit_scoped(std::vector<CompiledAction> const& actions) {
        auto outer = results_;
        bool const ok = visit_actions(actions);
        results_ = std::move(outer);
        return ok;
    }

    bool visit_action(CompiledAction const& action) {
        switch (action.type) {
            case RhsActionType::UPDATE:
            case RhsActionType::RETRACT:
                if (!check_mutation_target(action, action.target_var)) return false;
                break;
            case RhsActionType::FOR: {
                if (results_.contains(action.iter_var))
                    return fail(action, "FOR variable shadows a CALL result");
                for (auto const& name : action.iter_source_list) {
                    if (!check_fact(action, name)) return false;
                }
                if (!action.iter_source_var.empty() && !check_value(action, action.iter_source_var))
                    return false;
                bool const inserted = locals_.insert(action.iter_var).second;
                bool const ok = visit_scoped(action.body_actions);
                if (inserted) locals_.erase(action.iter_var);
                return ok;
            }
            case RhsActionType::CALL:
                for (auto const& arg : action.script_arguments) {
                    if (!check_assignment(action, arg)) return false;
                    if (arg.type == RhsValueType::VAR_REF &&
                        arg.var_ref.find('.') == std::string::npos && is_fact(arg.var_ref)) {
                        return fail(action, "CALL requires explicit fact fields");
                    }
                }
                if (is_value(action.script_result_var) || occupied_bindings_.contains(action.script_result_var))
                    return fail(action, "CALL result shadows an existing binding");
                results_.insert(action.script_result_var);
                return true;
            default:
                break;
        }

        for (auto const& assignment : action.assignments) {
            if (!check_assignment(action, assignment)) return false;
        }
        if (!check_expression(action, action.condition) ||
            !check_expression(action, action.switch_expr)) return false;

        if (!visit_scoped(action.then_actions) ||
            !visit_scoped(action.else_actions) ||
            !visit_scoped(action.body_actions)) return false;
        for (auto const& branch : action.switch_cases) {
            if (!check_expression(action, branch.value) || !visit_scoped(branch.actions))
                return false;
        }
        return true;
    }

    bool visit_actions(std::vector<CompiledAction> const& actions) {
        for (auto const& action : actions) {
            if (!visit_action(action)) return false;
        }
        return true;
    }

    RhsBindingScope const& bindings_;
    std::unordered_set<std::string> const& occupied_bindings_;
    std::unordered_set<std::string> const& globals_;
    std::unordered_set<std::string> locals_;
    std::unordered_set<std::string> results_;
    std::optional<StructuredError> error_;
};

} // namespace

std::optional<StructuredError> RhsParser::validate_bindings(
    std::vector<CompiledAction> const& actions,
    RhsBindingScope const& bindings,
    std::unordered_set<std::string> const& occupied_bindings,
    std::unordered_set<std::string> const& globals) {
    return BindingValidator(bindings, occupied_bindings, globals).validate(actions);
}

} // namespace rulesforge
