#include "rhs_parser.hpp"
#include "expression_descriptor.hpp"
#include <algorithm>
#include <map>

namespace rulesforge {
namespace {

class BindingBinder {
public:
    BindingBinder(RhsBindingScope const& bindings,
                  std::unordered_set<std::string> const& occupied_bindings,
                  std::unordered_set<std::string> const& globals,
                  std::vector<std::string>& match_names)
        : bindings_(bindings), occupied_bindings_(occupied_bindings) {
        match_names.clear();
        match_names.reserve(bindings.size());
        for (auto const& entry : bindings) {
            auto const& name = entry.first;
            match_ids_.emplace(name, next_id_++);
            match_names.push_back(name);
        }
        std::vector<std::string> names(globals.begin(), globals.end());
        std::sort(names.begin(), names.end());
        for (auto const& name : names) global_ids_.emplace(name, next_id_++);
    }

    std::optional<StructuredError> bind(std::vector<CompiledAction>& actions) {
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

    BindingAddress lookup(std::string const& name) const {
        if (auto i = locals_.find(name); i != locals_.end())
            return {BindingSource::Iterator, i->second};
        if (auto i = results_.find(name); i != results_.end())
            return {BindingSource::ScriptResult, i->second};
        if (auto i = match_ids_.find(name); i != match_ids_.end())
            return {BindingSource::Match, i->second};
        // A match name available in only some OR branches cannot silently
        // resolve to a global in the other branches.
        if (!occupied_bindings_.contains(name))
            if (auto i = global_ids_.find(name); i != global_ids_.end())
                return {BindingSource::Global, i->second};
        return {};
    }

    bool bind_name(CompiledAction const& action, std::string const& name, BindingAddress& out) {
        out = lookup(name);
        return out.source != BindingSource::Unresolved ||
            fail(action, "RHS uses undeclared variable '" + name + "'");
    }

    bool is_fact(std::string const& name, BindingAddress address) const {
        return address.source == BindingSource::Iterator ||
            (address.source == BindingSource::Match && bindings_.at(name) != BindingKind::Field);
    }

    bool bind_fact(CompiledAction const& action, std::string const& name,
                   BindingAddress& out, bool mutation = false) {
        if (!bind_name(action, name, out)) return false;
        if (out.source == BindingSource::Iterator) return true;
        if (out.source == BindingSource::Match &&
            (mutation ? bindings_.at(name) == BindingKind::Fact : is_fact(name, out)))
            return true;
        if (mutation && out.source == BindingSource::Match)
            return fail(action, "RHS mutation requires a fact binding, not read-only binding '" + name + "'");
        return fail(action, "RHS uses undeclared variable '" + name + "'");
    }

    bool bind_expression(CompiledAction const& action,
                         std::shared_ptr<ExpressionDescriptor> const& expr) {
        if (!expr) return true;
        auto ast = expr->inspect_ast();
        for (size_t ordinal = 0; ordinal < ast.variables->size(); ++ordinal) {
            auto const& variable = (*ast.variables)[ordinal];
            BindingAddress address;
            if (!bind_name(action, variable.binding, address)) return false;
            expr->bind_rhs_variable(ordinal, address);
        }
        return true;
    }

    bool bind_assignment(CompiledAction const& action, FieldAssignment& value) {
        if (value.type == RhsValueType::VAR_REF &&
            !bind_name(action, value.ref_binding, value.ref_address))
            return false;
        return bind_expression(action, value.numeric_expr);
    }

    bool visit_scoped(std::vector<CompiledAction>& actions) {
        auto outer = results_;
        bool const ok = visit_actions(actions);
        results_ = std::move(outer);
        return ok;
    }

    bool visit_action(CompiledAction& action) {
        switch (action.type) {
            case RhsActionType::UPDATE:
            case RhsActionType::RETRACT:
                if (!bind_fact(action, action.target_var, action.target_address, true)) return false;
                break;
            case RhsActionType::FOR: {
                if (results_.contains(action.iter_var))
                    return fail(action, "FOR variable shadows a CALL result");
                action.iter_source_addresses.resize(action.iter_source_list.size());
                for (size_t i = 0; i < action.iter_source_list.size(); ++i)
                    if (!bind_fact(action, action.iter_source_list[i], action.iter_source_addresses[i]))
                        return false;
                if (!action.iter_source_var.empty() &&
                    !bind_name(action, action.iter_source_var, action.iter_source_address))
                    return false;
                auto outer = locals_;
                action.iterator_id = next_id_++;
                locals_.insert_or_assign(action.iter_var, action.iterator_id);
                bool const ok = visit_scoped(action.body_actions);
                locals_ = std::move(outer);
                return ok;
            }
            case RhsActionType::CALL:
                for (auto& arg : action.script_arguments) {
                    if (!bind_assignment(action, arg)) return false;
                    if (arg.type == RhsValueType::VAR_REF &&
                        arg.var_ref == arg.ref_binding && is_fact(arg.ref_binding, arg.ref_address))
                        return fail(action, "CALL requires explicit fact fields");
                }
                if (lookup(action.script_result_var).source != BindingSource::Unresolved ||
                    occupied_bindings_.contains(action.script_result_var))
                    return fail(action, "CALL result shadows an existing binding");
                action.script_result_id = next_id_++;
                results_.emplace(action.script_result_var, action.script_result_id);
                return true;
            default:
                break;
        }

        for (auto& assignment : action.assignments)
            if (!bind_assignment(action, assignment)) return false;
        if (!bind_expression(action, action.condition) ||
            !bind_expression(action, action.switch_expr)) return false;

        if (!visit_scoped(action.then_actions) || !visit_scoped(action.else_actions) ||
            !visit_scoped(action.body_actions)) return false;
        for (auto& branch : action.switch_cases) {
            if (!bind_expression(action, branch.value) || !visit_scoped(branch.actions))
                return false;
        }
        return true;
    }

    bool visit_actions(std::vector<CompiledAction>& actions) {
        for (auto& action : actions)
            if (!visit_action(action)) return false;
        return true;
    }

    RhsBindingScope const& bindings_;
    std::unordered_set<std::string> const& occupied_bindings_;
    std::map<std::string, BindingId> match_ids_;
    std::map<std::string, BindingId> global_ids_;
    std::map<std::string, BindingId> locals_;
    std::map<std::string, BindingId> results_;
    BindingId next_id_ = 0;
    std::optional<StructuredError> error_;
};

} // namespace

std::optional<StructuredError> RhsParser::bind_actions(
    std::vector<CompiledAction>& actions,
    RhsBindingScope const& bindings,
    std::unordered_set<std::string> const& occupied_bindings,
    std::unordered_set<std::string> const& globals,
    std::vector<std::string>& match_names) {
    return BindingBinder(bindings, occupied_bindings, globals, match_names).bind(actions);
}

} // namespace rulesforge
