#include "execution/cpp_rhs_action_plan_builder.hpp"

namespace rulesforge {
namespace {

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
        case RhsActionType::SWITCH:
        case RhsActionType::FOR:
        case RhsActionType::WHILE:
        case RhsActionType::BREAK:
        case RhsActionType::CONTINUE:
            return false;
    }
    return false;
}

} // namespace

bool CppRhsActionPlanBuilder::build(std::vector<CompiledAction> const& actions,
                                    CppRhsActionScript& out,
                                    std::string* reason_out,
                                    bool allow_loop_control) {
    out = CppRhsActionScript{};
    if (actions.empty()) {
        return true;
    }

    auto validate_actions = [&](auto const& self,
                                std::vector<CompiledAction> const& items,
                                bool in_loop,
                                bool record_top_level,
                                CppRhsActionScript& plan_out) -> bool {
        for (CompiledAction const& action : items) {
            if (is_linear_command_action(action)) {
                if (record_top_level) {
                    plan_out.command_actions.push_back(&action);
                }
                continue;
            }

            if (action.type == RhsActionType::IF) {
                if (!action.condition) {
                    if (reason_out) *reason_out = "condition_missing";
                    return false;
                }
                if (record_top_level) {
                    plan_out.condition_actions.push_back(&action);
                }
                if (!self(self, action.then_actions, in_loop, record_top_level, plan_out)) return false;
                if (!self(self, action.else_actions, in_loop, record_top_level, plan_out)) return false;
                continue;
            }

            if (action.type == RhsActionType::SWITCH) {
                if (!action.switch_expr) {
                    if (reason_out) *reason_out = "condition_missing";
                    return false;
                }

                bool has_case = false;
                SwitchCase const* default_case = nullptr;
                for (auto const& switch_case : action.switch_cases) {
                    if (switch_case.is_default) {
                        default_case = &switch_case;
                        continue;
                    }
                    if (!switch_case.value) {
                        if (reason_out) *reason_out = "condition_missing";
                        return false;
                    }
                    if (record_top_level) {
                        plan_out.condition_actions.push_back(&action);
                    }
                    if (!self(self, switch_case.actions, in_loop, record_top_level, plan_out)) return false;
                    has_case = true;
                }

                if (default_case) {
                    if (!self(self, default_case->actions, in_loop, record_top_level, plan_out)) return false;
                } else if (!has_case) {
                    if (reason_out) *reason_out = "condition_missing";
                    return false;
                }
                continue;
            }

            if (action.type == RhsActionType::FOR) {
                if (!self(self, action.body_actions, true, false, plan_out)) {
                    return false;
                }
                if (record_top_level) {
                    plan_out.for_actions.push_back(&action);
                }
                continue;
            }

            if (action.type == RhsActionType::WHILE) {
                if (!action.condition) {
                    if (reason_out) *reason_out = "condition_missing";
                    return false;
                }
                if (action.max_iterations <= 0) {
                    if (reason_out) *reason_out = "while_limit_invalid";
                    return false;
                }
                if (!self(self, action.body_actions, true, false, plan_out)) {
                    return false;
                }
                if (record_top_level) {
                    plan_out.while_actions.push_back(&action);
                }
                continue;
            }

            if (action.type == RhsActionType::BREAK || action.type == RhsActionType::CONTINUE) {
                if (!in_loop) {
                    if (reason_out) *reason_out = "control_flow_unsupported";
                    return false;
                }
                continue;
            }

            if (reason_out) *reason_out = "control_flow_unsupported";
            return false;
        }
        return true;
    };

    if (!validate_actions(validate_actions, actions, allow_loop_control, true, out)) {
        out = CppRhsActionScript{};
        return false;
    }

    out.root_actions.reserve(actions.size());
    for (auto const& action : actions) {
        out.root_actions.push_back(&action);
    }
    return true;
}

} // namespace rulesforge
